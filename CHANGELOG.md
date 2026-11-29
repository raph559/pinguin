# Changelog

All notable changes to Pinguin are documented in this file.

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
