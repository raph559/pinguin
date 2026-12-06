# Pinguin Architecture

Pinguin runs AArch64 Linux programs directly on Apple Silicon iOS devices (and on an AArch64 Linux test host) without a hypervisor or full-system CPU emulator. Because both guest and host are AArch64, most guest instructions execute verbatim on the host CPU after being copied into JIT memory. Pinguin translates only the instructions whose semantics conflict with Darwin or iOS, and emulates the Linux kernel interface in userspace.

## 1. Execution Model and Dynamic Binary Translation

Guest code pages are mapped readable/writable (`PROT_READ` / `PROT_WRITE`, never `PROT_EXEC`) in the host address space. Execution always runs from a separate translation cache (`core/translate.c`, default 256 MiB).

### Decoder (`core/a64.c`, `core/a64.h`)

The translator decodes blocks of up to 128 instructions, stopping at control-flow boundaries. Every instruction is classified into one of 17 kinds:

- **Copied verbatim (`A64_COPY`):** Arithmetic, SIMD/FP, loads/stores, atomics, and crypto instructions that do not touch `x18` or the PC.
- **System calls (`A64_SVC`):** Rewritten to save guest state and exit to the C dispatcher (`core/dispatch.c`), which routes either to the Linux syscall table (`core/syscall.c`) or, when `x8 == 0x4d44`, to the hostcall bridge (`core/hostcall.c`). A hostcall stub's `svc` first tries `md_fast_hostcall`, which makes calls marked fast without the exit (section 6).
- **Thread pointer (`A64_MRS_TPIDR`, `A64_MSR_TPIDR`):** Linux stores TLS in `TPIDR_EL0`, while Darwin reserves `TPIDR_EL0` / `TPIDRRO_EL0` for its own libpthread TSD. Pinguin redirects guest `TPIDR_EL0` reads and writes to a dedicated field inside the per-thread `md_ctx` structure.
- **EL1 CPU ID registers (`A64_MRS_ID`):** Trapped and answered via `md_host_idreg()` (`DCZID_EL0`, feature registers, etc.) so guest libraries do not fault on Darwin.
- **Platform register `x18`:** Darwin reserves `x18` for the kernel/platform ABI; modifying it in userspace corrupts iOS state or gets clobbered on context switch. `a64_uses_x18()` detects any instruction naming `x18`, allocates a temporary scratch register not used by the instruction, loads the saved guest `x18` from `md_ctx`, executes the rewritten instruction, and writes `x18` back. (An `x18_raw` config option exists solely to probe host behavior.)
- **PC-relative instructions (`A64_ADR`, `A64_ADRP`, `A64_LDR_LIT`):** Because translated code runs at a different virtual address from the original guest text, the translator materializes the original guest target address directly as constants.
- **Control flow (`B`, `BL`, `B.cond`, `CBZ`/`CBNZ`, `TBZ`/`TBNZ`, `BR`, `BLR`, `RET`):**
  - Direct branches emit an exit stub that, on first execution, patches itself via `md_chain()` to branch straight to the target translated block.
  - Indirect branches (`BR`, `BLR`, `RET`) probe a lock-free direct-mapped hash table of 2^20 slots (`md_lookup_table`) in assembly (`core/entry_darwin.S`, `core/entry_linux.S`) before falling back to C translation on a miss.
  - Calls (`BL`, `BLR`) are translated with a host `bl` over a landing, a block prologue followed by a chained branch to the return address, and the table maps a return address to that landing (`landing_for`). A `RET` looks up through `md_lookup_ret`, which enters the landing with a host `ret`, so the CPU's return predictor expects it; a single indirect branch shared by every return was mispredicted most of the time.

### Self-Modifying Code and Cache Reset

Translated guest pages are write-protected via `core/codewatch.c`. When a guest writes to a page that already has translated blocks (such as a JIT compiler or dynamic linker relocation), the host fault handler intercepts the write, calls `md_cache_invalidate_page()` to retire blocks from that page, restores write permission, and retries the store.

When the 256 MiB translation cache fills up or open-addressed table load exceeds 50%, `safepoint_reset()` sets an atomic barrier, requests all guest threads to exit translated code at their next block boundary check (`md_request_all_exits`), waits until `md_in_guest == 0`, clears the cache, and resumes execution.

## 2. Host Backends (`host/`)

Platform specifics sit behind the narrow interface in `host/host.h`.

### Darwin / iOS (`host/host_darwin.c`)

- **Dual-mapped JIT memory:** Reserves anonymous memory with `mmap` and creates a second alias via `mach_vm_remap` so the translator writes to an `rw` view while the CPU executes from an `rx` view (`W^X` compliant).
- **iOS 26+ TXM authorization:** When running under a debugger (`P_TRACED`), `prepare_jit_region()` executes `brk #0x69` with `(rx_addr, size)` in `x0, x1`, which StikDebug intercepts to authorize executable pages under Apple's Trusted Execution Monitor.
- **Fast context lookup:** Creates a `pthread_key_t` once and indexes Darwin's TSD array directly from `TPIDRRO_EL0` (`md_host_ctx_offset = key * sizeof(void *)`), letting assembly trampolines locate `md_ctx` without a function call.
- **Mach exception handling:** Per-thread Mach exception ports catch memory faults in guest code. If `md_fault_from_host()` resolves a code-write or copy-on-write fault, execution retries transparently. Otherwise, the exception handler redirects the host thread to an exit trampoline without touching the guest's stack pointer, avoiding fatal double-faults when a guest crashes with a misaligned `sp`.

### Linux Test Host (`host/host_linux.c`)

- Uses standard `mmap` + POSIX `SIGSEGV`/`SIGBUS` handlers on an alternate signal stack, reading `md_ctx` through `TPIDR_EL0`.
- Supports `MD_NATIVE_PAGE_SIZE=16384` so tests on 4 KiB Linux machines exercise the exact 16 KiB host page logic used on iOS.

## 3. ELF Loader and 4 KiB Guest Granularity (`core/loader.c`, `core/sys_mm.c`)

iOS hardware uses 16 KiB pages, whereas AArch64 Linux binaries and glibc frequently map segments and `mmap` regions at 4 KiB boundaries. Pinguin tracks guest virtual memory areas (`struct md_mapping`) at 4 KiB granularity while managing underlying host pages at `md_host_page_size()`.

The ELF loader supports static, static-PIE, and dynamically linked (`PT_INTERP`) AArch64 binaries, populating `AT_PHDR`, `AT_ENTRY`, `AT_PAGESZ`, `AT_HWCAP`, `AT_RANDOM`, and initial stack frames.

**Virtual `< 4 GiB` backing:** iOS reserves the low 4 GiB of virtual address space (`__PAGEZERO`). Position-independent ARM64 executables (`ET_DYN`) load above 4 GiB directly. When a guest or FEX asks for addresses below 4 GiB (`MAP_FIXED`, `MAP_32BIT`, non-fixed `< 4 GiB` hints, or `0x4d46` op 5), Pinguin reserves a 4 GiB-aligned backing region (`p->low_base`, with the first 64 KiB kept `PROT_NONE` for null-pointer faults) and translates guest pointers in `[64 KiB, 4 GiB)` across syscalls, signals, futexes, FEX JIT code, and FEX host thunks. This covers non-PIE x86-64 binaries, Mono JIT, 32-bit `i386` binaries, and Wine/Proton PE images.

**x86 and compat launch (`core/loader.c`):** `md_native_set_x86_interp()` intercepts `EM_X86_64` and `EM_386` `execve` calls (like Linux `binfmt_misc`) and runs them through `steam/x86-exec`. `md_native_add_exec_redirect()` redirects Steam's container wrappers (`FEX-Emu/fex-compat-tool`, `SteamLinuxRuntime_*/_v2-entry-point`, `scout-on-soldier-entry-point-v2`, `pressure-vessel-wrap`) through `steam/compat-exec`, since Pinguin does not provide Linux user or mount namespaces.

## 4. Processes, Threads, and Signals (`core/procs.c`, `core/threads.c`, `core/signal.c`, `core/futex.c`)

iOS forbids spawning child OS processes with `fork()`/`execve()`. Pinguin therefore hosts all Linux processes inside the single embedding host process:

- **Threads:** Each Linux thread (`clone` / `clone3` with `CLONE_THREAD`) runs on a host `pthread` with its own `md_ctx`, guest stack, and signal mask. Linux futexes (`core/futex.c`) map onto Darwin/Linux wait primitives (`__ulock_wait` / `FUTEX_WAIT`).
- **Processes (`fork` and `execve`):** On `fork`, the parent process's threads are frozen while the child runs in its memory until `execve` replaces the address space or the child exits (covering the dominant `fork + exec` pattern in shells and launchers). An opt-in copy-on-write snapshot mode (`MD_NATIVE_LAZY_FORK=1`) allows parent and child to diverge when needed. Deadlock detection (`md_proc_deadlock_check`) prevents a frozen parent / waiting child pair from hanging indefinitely.
- **Signals:** Guest signal handlers (`rt_sigaction`), masks (`rt_sigprocmask`), alternate stacks (`sigaltstack`), and return frames (`rt_sigreturn`) are managed in userspace. Signals are checked at block exits and blocking syscall boundaries, and unrecoverable hardware faults convert into guest `SIGSEGV`/`SIGBUS`/`SIGILL`/`SIGTRAP` with faulting library and offset logging.

## 5. Virtual Filesystem and `/proc` (`core/vfs.c`, `core/fdtable.c`, `core/sys_fs.c`)

All guest paths are resolved relative to `cfg.root` using component-wise symlink resolution (`md_vfs_resolve`, guarding against loops and `..` escapes). Guest file descriptors live in a per-process `fdtable` separating regular host descriptors, in-process pipes (`core/pipe.c`), virtual `/proc` files, sockets, `epoll`, `eventfd`, `timerfd`, and `memfd` objects.

Pinguin synthesizes `/dev` (`null`, `zero`, `urandom`, `random`, `tty`, `stdin`, `stdout`, `stderr`, `fd/*`) and `/proc` (`/proc/self/*`, `/proc/<pid>/{exe,cwd,fd,task,maps,stat,status,cmdline,environ,limits,mountinfo}`, `/proc/cpuinfo`, `/proc/meminfo`, `/proc/uptime`, `/proc/loadavg`, `/proc/mounts`, `/proc/filesystems`, `/proc/sys/kernel/*`). Opening `/proc/self/fd/N` reopens the underlying host file with the requested access mode (required by Chromium shared memory).

## The layer's devices

Besides `/dev/null` and friends, the layer serves two devices of its own (`core/devices.c`):

- `/dev/input/event0`: a virtual Xbox 360 controller (up to 16 concurrent readers), answering the evdev ioctls SDL2, SDL3, Godot, Unity, Steam Input, and Wine use. The embedding app feeds it with `md_native_set_gamepad()`.
- `/dev/snd/controlC0` and `/dev/snd/pcmC0D0p`: a real-time ALSA sound card (`core/sound.c`) supporting up to 16 concurrent playback streams resampled and software-mixed into the 48 kHz stereo host sink (`md_native_set_audio_sink()`), plus `/dev/pinguin-audio` for raw PCM.

## 6. Hostcall Bridge and OpenGL ES / EGL Forwarding (`core/hostcall.c`, `gl/`)

Guest code can invoke native host C functions registered via `md_native_set_hostcalls()`:

```asm
mov x16, #<index>
mov x8, #0x4d44
svc #0
```

`md_hostcall_frame()` marshals arguments from the Linux AArch64 AAPCS64 calling convention into either Darwin's packed-stack ABI (where narrow arguments `< 8` bytes pack tightly on the stack) or Linux's 8-byte-slot ABI, then invokes the target via `core/hostcall_darwin.S` or `core/hostcall_linux.S`.

Calls the host marks fast (`md_native_set_fast_hostcalls()`: short, never blocking, never calling back, such as Vulkan command recording) skip the dispatcher. The translator turns a stub's `mov x8, #0x4d44; svc #0` into a call to `md_fast_hostcall` (`core/entry_*.S`), which checks the call's mark, switches to the host's stack (and, on Linux, to the host's thread pointer) and calls the function with the guest's argument registers as they are; this is done only for calls whose arguments all travel in registers and none narrower than 32 bits, so Linux and Darwin pass them alike. Any other call returns a refusal and the block exits as for any `svc`.

`gl/gen.py` parses Khronos EGL and GLES 2.0/3.0/3.1/3.2 headers and generates:
- `gl/generated/gl_functions.h`: hostcall signatures for 945 EGL and GLES functions.
- `gl/generated/gles_stubs.S` and `gl/generated/egl_stubs.S`: guest shared libraries (`libGLESv2.so.2`, `libEGL.so.1`) that trap into hostcalls.
- `gl/guest_egl.c`: maps guest X11 window surfaces to host pbuffers and blits frames back via `XPutImage` on `eglSwapBuffers`.
- `gl/host_gl.c`: resolves symbols from the host's EGL/GLES libraries (ANGLE on Metal on iOS; Mesa on the Linux test host).

Vulkan is forwarded the same way (`vk/`). `vk/gen.py` parses `vulkan_core.h` and generates the entry points of a guest `libvulkan.so.1` that stands for both the loader and the driver; `vk/host_vk.c` resolves them in the host's Vulkan (KosmicKrisp on Metal 4 on iOS, built with the patches in `tools/kosmickrisp/patches/`, or the Linux loader with lavapipe in the PC test). Structures, handles and mapped memory pass through unchanged, since guest pointers are host pointers. Allocation callbacks are dropped (`vk/guest_vulkan.c`). `VK_EXT_debug_report` and `VK_EXT_debug_utils` are the guest library's own (`vk/guest_debug.c`), as a Linux loader provides them: callbacks are accepted and never called. `md_vk_host_table()` returns one table holding both the GLES and the Vulkan hostcalls.

The window system is the guest library's own (`vk/guest_wsi.c`): `VK_KHR_surface`, `VK_KHR_xcb_surface`, `VK_KHR_xlib_surface` and `VK_KHR_swapchain`. Swapchains advertise both `VK_FORMAT_B8G8R8A8_UNORM` and `VK_FORMAT_B8G8R8A8_SRGB` and handle window resizes (`VK_ERROR_OUT_OF_DATE_KHR`). When presenting through X11, images copy into host-visible memory and go to the window with `xcb_put_image`. Queue submissions are serialised in the guest library, because acquiring an image submits to the queue and an app may acquire on one thread while another submits (zink does).

`vkGetDeviceProcAddr` asks the host what the device has, so a function of an extension the device did not enable is not handed out: a Linux loader's entry point for one jumps to nothing. A Linux loader also exports only some functions; the host table takes the others from `vkGetInstanceProcAddr` once an instance exists.

Desktop OpenGL is not forwarded call by call. Mesa in the guest draws it on this Vulkan with its zink driver (`MESA_LOADER_DRIVER_OVERRIDE=zink`, `GALLIUM_DRIVER=zink`, and `LIBGL_KOPPER_DRI2=1` since the X server has no DRI3), presenting through the window system above. With `VK_EXT_transform_feedback` implemented in KosmicKrisp, zink reports OpenGL 3.3 Core on Apple9 (iPhone 16 Pro) and 4.6 Core on Apple11+. 64-bit (`x86-64`) and 32-bit (`i386`) programs reach the same Mesa and Vulkan libraries through FEX's thunks (`HostThunks`, `HostThunks_32`, `GuestThunks`, `GuestThunks_32`), built by `tools/fex/build-fex.sh` with `< 4 GiB` pointer translation. x86 programs that are not Steam's (Java, Minecraft) load their libraries from Pinguin's own x86 root (`/opt/pinguin/x86root`, from Debian's packages: `tools/x86root`); Steam games use the root assembled from Steam Linux Runtime 4.

A swapchain whose window fills the X screen skips the X server: once the queue is past the present's semaphores, `mdh_vk_present` hands the image to the host, which takes its Metal texture from KosmicKrisp (`vkGetMemoryMetalHandleEXT`) and passes it to the app's presenter (`md_native_set_presenter`). The iOS app has the GPU copy it into its `CAMetalLayer` drawable (wrapping sRGB swapchain textures in a `BGRA8Unorm` texture view so the copy stays zero-copy) and returns once the copy is done, so the guest may draw into the image again. Without a presenter (`mdlinux`), or for a texture the app cannot take, the swapchain puts its frames into the X window as before. Presentation is paced to the screen's refresh rate (`MD_DISPLAY_HZ`, up to 120 Hz on ProMotion), with optional FSR 1.0 or MetalFX spatial scaling and frame generation.

## 7. FEX's Code Run as It Is (`core/jitpool.c`)

x86-64 programs run under FEX, an AArch64 Linux program that compiles x86 code into AArch64 code at run time. Translating FEX's output again would cost every indirect branch and return a trip through `md_lookup`; instead, with `MD_NATIVE_FEX_JIT=native`, the CPU runs it directly. Pinguin's FEX ([github.com/raph559/FEX](https://github.com/raph559/FEX), branch `pinguin`) asks for its code memory through a private system call, `0x4d46` (`FEXCore/Utils/JITMemory.h` in the fork):

| Op | Meaning |
| --- | --- |
| 0 | The mode, and the distance from where code runs to where it is written (iOS: a second view; Linux: 0) |
| 1 | Code memory of a given size: its address, where the code runs |
| 2 | Gives memory back |
| 3 | A thunk through which FEX's code calls one of FEX's functions, which Pinguin still translates |
| 4 | Registers FEX's compiler counters for the periodic report |
| 5 | Queries or lazily reserves the process's 4 GiB-aligned `< 4 GiB` backing aperture (`p->low_base`) |

The memory is the end of the translator's region (`md_cache_init`), since iOS's debugger authorises one region per launch. Crossing between the two kinds of code:

- **Translated to native.** md_lookup's table maps a place in FEX's code to itself, but only a place that follows a `bl` or `blr`: a return lands there, and x16/x17 hold nothing across it. Every other entry, from the dispatch loop, is exact: `md_native_resume` loads every register from the context (on Darwin through an exception at a trap load), because FEX keeps x86 registers in x16/x17. A guest `br` or `blr` looks up through `md_lookup_br`, which leaves for the loop rather than jump into FEX's code.
- **Native to translated.** FEX's calls out go through thunks (op 3), which enter `md_lookup` like an indirect branch of translated code. Any other jump out of FEX's code faults on fetch (its targets are never host-executable) and leaves with every register saved.
- **Faults and signals.** A fault in FEX's code leaves through the fault handlers with the raw pc, and the guest's handler sees exactly the state FEX's code had. A thread asked to leave guest code while in FEX's code is moved out by a kicker thread.
- **Processes.** `fork` saves and restores FEX's code memory with the rest of the parent's, cleaning the instruction cache over what it puts back. Memory handed out again is cleaned too: Linux does that for new executable memory, and FEX relies on it.

When FEX's buffer fills, it starts a new one and sends every thread out of the older ones, which go back to Pinguin once no thread holds them (a thread asleep in a system call still does). With no room left, FEX takes a smaller buffer, then memory of its own, which Pinguin translates. `MD_NATIVE_JIT_DUAL=1` gives the Linux test host iOS's two views, and `tests/test_native_jit.py` with `tests/guest/nativejit.c` checks the contract.
