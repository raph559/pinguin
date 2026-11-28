<p align="center">
  <img src="docs/images/banner.png" alt="Pinguin: a Linux guest block next to the code that runs on the iPhone. Most instructions are copied as they are; tpidr_el0 reads and svc #0 are rewritten." width="100%">
</p>

<p align="center">
  <a href="https://github.com/raph559/pinguin/actions/workflows/ci.yml"><img src="https://github.com/raph559/pinguin/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-13263a.svg" alt="License: Apache-2.0"></a>
</p>

Pinguin runs AArch64 Linux binaries directly on iPhone and iPad, without a virtual machine. Guest instructions are copied nearly unchanged into JIT memory and executed on the host CPU.

Only the instructions Darwin cannot execute verbatim are rewritten: `svc`, `tpidr_el0` accesses, EL1 ID register reads, uses of the `x18` platform register, PC-relative loads and address calculations, and control-flow transfers. Above the translator sits a userspace Linux kernel interface built on Darwin and POSIX: `fork` and `execve`, threads, futexes, signals, a virtual filesystem, sockets, SysV IPC, timers, synthesized `/proc` and `/dev`, and a hostcall bridge for OpenGL ES and EGL.

> [!NOTE]
> Pinguin needs JIT. On iOS, executable JIT pages are only granted to development-signed apps while a debugger is attached (for example through StikDebug), so it can only be sideloaded. It started as the native execution engine of Pinguin, to run Steam's ARM64 Linux client.

## How it works

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/pipeline-dark.png">
  <img src="docs/images/pipeline-light.png" alt="Pipeline: Linux ELF, then loader and VMA, then the A64 block JIT, which forks into 180 Linux syscalls with a VFS, and the hostcall ABI for 945 EGL and GLES calls." width="100%">
</picture>

The core runtime (`core/`, `host/`, `include/`) is about 8,300 lines of C11 and AArch64 assembly, with no dependencies beyond `libpthread` and `libdl`. [docs/architecture.md](docs/architecture.md) covers the translator, the dual-mapped JIT, 4 KiB guest pages on 16 KiB hosts, and in-process `fork`.

## Status

| Workload | Where | State |
| --- | --- | --- |
| M1 self-test: `bash`, coreutils, pipelines, `fork`, signals, files | iPhone 16 Pro, iOS 27.2.1 | 12 of 14 checks pass |
| Ubuntu `python3` (non-PIE `ET_EXEC`) | iPhone 16 Pro, iOS 27.2.1 | Blocked: its fixed addresses fall inside iOS's reserved 4 GiB `__PAGEZERO` |
| X11: `Xtigervnc`, `xdemineur`, `matchbox-window-manager` in one `mdlinux` | Linux test host | Working |
| OpenGL ES 2.0 to 3.2 and EGL, 945 calls forwarded via hostcalls | Linux test host (Mesa) | Working; targets ANGLE on Metal on iOS |
| Steam ARM64 client: self-update and `steamwebhelper` start | Linux test host | Partial |

X11, GLES/EGL and Steam are still being validated on iPhone.

## Build and test on Linux

Development and CI cross-compile for `aarch64-linux-gnu` and run under `qemu-aarch64-static`, on any x86_64 or ARM64 Linux machine, WSL2 included.

The unit tests need `clang`, `lld`, `qemu-user-static` and the AArch64 cross libc packages (`libc6-arm64-cross`, `libc6-dev-arm64-cross`, `linux-libc-dev-arm64-cross`, `libgcc-13-dev-arm64-cross`, `libgcc-s1-arm64-cross`):

```sh
make build/linux/mdlinux build/linux/unit guests

make check                              # 27 unit tests, 4 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check    # again, simulating iOS 16 KiB pages
```

The integration suite needs the full toolchain. `tools/host-toolchain.sh` fetches an unprivileged sysroot and `qemu-aarch64-static`, and unpacks a guest Ubuntu ARM64 rootfs from `~/.cache/pinguin-port/ubuntu-r1-rc5.tar.zst` (`make gl` also needs the Khronos headers):

```sh
bash tools/host-toolchain.sh
. ~/.cache/pinguin-native/env.sh
make all && make check
cd tests && python3 -m unittest discover -p 'test_native_*.py'
```

[docs/embedding.md](docs/embedding.md) lists the `mdlinux` options, X11 capture with `tools/session.py`, and the debugging variables (`MD_NATIVE_TRACE`, `MD_NATIVE_PAGE_SIZE`, `MD_NATIVE_LAZY_FORK`, `MD_NATIVE_LOG_EXITS`, `MD_NATIVE_STATS`).

## Embedding

Apps embed Pinguin through one header, [`include/mdnative.h`](include/mdnative.h):

```c
#include "mdnative.h"

const char *argv[] = {"/usr/bin/bash", "-c", "echo hello from linux", NULL};
const char *envp[] = {"PATH=/usr/bin:/bin", "HOME=/home/deck", NULL};

md_native_config cfg = {
    .root      = "/path/to/guest/rootfs",
    .argv      = argv,
    .envp      = envp,
    .cwd       = "/",
    .stdio     = {0, 1, 2},
    .log_fd    = 2,
    .jit_bytes = 0, // 0 selects the default 256 MiB translation cache
};

int wait_status = md_native_run(&cfg);
```

From another host thread, `md_native_connect_unix` connects to a guest `AF_UNIX` socket and `md_native_dump` logs every live guest thread and its current syscall. `md_native_set_hostcalls` exposes native C functions to guest libraries; the GL bridge uses it.

## Repository layout

```text
core/       A64 decoder, block JIT, dispatcher, ELF loader, VFS, processes,
            threads, signals, futexes, hostcall ABI, and the syscalls (sys_*.c)
host/       Darwin backend (JIT via mach_vm_remap and TXM, TPIDRRO_EL0 TSD,
            Mach exceptions) and the Linux test-host backend
include/    mdnative.h, the embedding API
gl/         generator and guest libEGL / libGLESv2 stubs, host dispatch table
frontend/   mdlinux, the standalone Linux runner
selftest/   on-device M1 self-test and its expected output
steam/      shims used during Steam bring-up
tests/      27 C unit tests, 8 guest ELF tests, 62 Python integration tests
tools/      cross-toolchain setup and the X11 session recorder
docs/       architecture, syscall reference, embedding guide
site/       project site source (not published)
```

## Security

Guest code runs inside the host process with JIT enabled. Pinguin is a compatibility layer, not a sandbox. Read [SECURITY.md](SECURITY.md) before running untrusted binaries or reporting a vulnerability.

## Contributing

Bug reports, syscall implementations, iPhone test logs and documentation fixes are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) has the build requirements, conventions and test instructions; [docs/syscalls.md](docs/syscalls.md) lists every implemented syscall.

## License

[Apache License 2.0](LICENSE). See [NOTICE](NOTICE) for attribution.
