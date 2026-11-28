# Pinguin

[![CI](https://github.com/raph559/pinguin/actions/workflows/ci.yml/badge.svg)](https://github.com/raph559/pinguin/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)
[![Platform: iOS & AArch64 Linux](https://img.shields.io/badge/Platform-iOS%20%7C%20AArch64%20Linux-222222.svg)](docs/architecture.md)

Pinguin runs AArch64 Linux binaries directly on iPhone and iPad without a virtual machine. Guest instructions are copied nearly unchanged into JIT memory and executed on the host CPU. Only instructions that cannot execute verbatim on Darwin are rewritten: `svc`, `tpidr_el0` accesses, EL1 ID register reads, `x18` platform-register uses, PC-relative loads and address calculations, and control-flow transfers. Above the translator sits a userspace Linux kernel interface built on Darwin and POSIX primitives: processes with `fork` and `execve`, threads, futexes, signals, virtual filesystem, sockets, SysV IPC, timers, synthesized `/proc` and `/dev`, and a hostcall bridge for OpenGL ES / EGL.

Pinguin requires JIT. On iOS, executable JIT pages are authorized for development-signed apps when a debugger attaches (for example through StikDebug), so distribution is sideloading-only. Pinguin started as the native execution engine of Pinguin to run Steam's ARM64 Linux client.

Documentation: [Architecture](docs/architecture.md) | [Syscall Reference](docs/syscalls.md) | [Embedding & CLI Guide](docs/embedding.md) | [Contributing](CONTRIBUTING.md)

## How it works

```text
  Linux AArch64 ELF (PIE / dynamic / static)
                      |
                      v
        +----------------------------+
        |   ELF Loader & 4 KiB VMA   |  Handles 4 KiB guest pages on 16 KiB iOS hosts
        +----------------------------+
                      |
                      v
        +----------------------------+
        |  A64 -> A64 Block JIT      |  Copies native A64; rewrites SVC, TPIDR_EL0,
        |  (Dual RW/RX + Chaining)   |  x18, ADRP/ADR/LDR-lit, branches, ID regs
        +----------------------------+
                      |
         +------------+------------+
         |                         |
         v                         v
  180 Linux Syscalls        Hostcall Bridge (x8=0x4d44)
  Processes, threads,       945 forwarded EGL / GLESv2+3
  signals, VFS, /proc,      entry points (ANGLE on Metal
  sockets, epoll, SysV IPC  on iOS, Mesa on Linux host)
         |                         |
         +------------+------------+
                      v
         Darwin (iOS) / Linux Host Backend
```

The core runtime (`core/`, `host/`, `include/`) is ~8,300 lines of C11 and AArch64 assembly with no external library dependencies beyond `libpthread` and `libdl`.

## Current status

| Target / Subsystem | Status | Notes |
| --- | --- | --- |
| **iPhone 16 Pro (iOS 27.2.1)** | 12 / 14 M1 self-test checks pass | `bash`, coreutils, pipelines, command substitution, `fork`, signals, file operations. |
| **Non-PIE binaries on iOS** | Blocked | Ubuntu's `python3` is `ET_EXEC` mapped below iOS's reserved 4 GiB `__PAGEZERO` region and cannot be placed at its fixed address yet. |
| **X11 (Linux test host)** | Working | `Xtigervnc` and X11 clients (`xdemineur`, `matchbox-window-manager`) run inside a single `mdlinux` instance. |
| **OpenGL ES / EGL (Linux test host)** | Working | 945 EGL and GLES 2.0 to 3.2 calls forwarded via hostcalls (tested with Mesa on Linux; targets ANGLE on Metal on iOS). |
| **Steam ARM64 client (Linux test host)** | Partial | Updates itself and starts its Chromium web helper (`steamwebhelper`). Not device-validated yet. |

Device validation of X11, GLES/EGL, and Steam on iOS is in progress.

## Quick start (Linux host)

Host development and automated testing cross-compile Pinguin for `aarch64-linux-gnu` and run it under `qemu-aarch64-static`. Any x86_64 or ARM64 Linux environment (including WSL2) works.

### 1. Run the C unit tests (standalone)

Requires `clang`, `lld`, `qemu-user-static`, and the AArch64 cross libc packages (`libc6-arm64-cross`, `libc6-dev-arm64-cross`, `linux-libc-dev-arm64-cross`, `libgcc-13-dev-arm64-cross`, `libgcc-s1-arm64-cross`).

```sh
# Build the runner, unit test binary, and freestanding guest test ELFs
make build/linux/mdlinux build/linux/unit guests

# Run all 27 unit tests (default 4 KiB host page size)
make check

# Run again simulating iOS 16 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check
```

### 2. Full toolchain and integration suite

`tools/host-toolchain.sh` fetches an unprivileged sysroot, `qemu-aarch64-static`, and unpacks a guest Ubuntu ARM64 rootfs (requires a rootfs tarball at `~/.cache/pinguin-port/ubuntu-r1-rc5.tar.zst` and Khronos headers for `make gl`):

```sh
bash tools/host-toolchain.sh
. ~/.cache/pinguin-native/env.sh
make all
make check
cd tests && python3 -m unittest discover -p 'test_native_*.py'
```

See [docs/embedding.md](docs/embedding.md) for `mdlinux` CLI options, `tools/session.py` X11 capture, and debugging environment variables (`MD_NATIVE_TRACE`, `MD_NATIVE_PAGE_SIZE`, `MD_NATIVE_LAZY_FORK`, `MD_NATIVE_LOG_EXITS`, `MD_NATIVE_STATS`).

## Embedding API

Applications embed Pinguin through a single C header, [`include/mdnative.h`](include/mdnative.h):

```c
#include "mdnative.h"

const char *argv[] = {"/usr/bin/bash", "-c", "echo hello from linux", NULL};
const char *envp[] = {"PATH=/usr/bin:/bin", "HOME=/home/deck", NULL};

md_native_config cfg = {
    .root = "/path/to/guest/rootfs",
    .argv = argv,
    .envp = envp,
    .cwd = "/",
    .stdio = {0, 1, 2},
    .log_fd = 2,
    .jit_bytes = 0, // 0 selects the default 256 MiB translation cache
};

int wait_status = md_native_run(&cfg);
```

Host code can also connect directly to guest `AF_UNIX` stream sockets (`md_native_connect_unix`), dump live guest threads and active syscalls (`md_native_dump`), and expose native C functions to guest libraries (`md_native_set_hostcalls`).

## Repository layout

| Path | Contents |
| --- | --- |
| `core/` | AArch64 decoder (`a64.c`), block JIT translator (`translate.c`), dispatcher (`dispatch.c`, `entry_*.S`), ELF loader, VFS, process/thread/signal/futex managers, hostcall ABI, and 180 Linux syscalls (`sys_*.c`). |
| `host/` | Platform backends: `host_darwin.c` (iOS JIT via `mach_vm_remap` + TXM `brk #0x69`, `TPIDRRO_EL0` TSD, Mach exceptions) and `host_linux.c` (Linux test host, POSIX signals, configurable page size). |
| `include/` | Public embedding header (`mdnative.h`). |
| `gl/` | Khronos header code generator (`gen.py`), guest `libEGL.so.1` / `libGLESv2.so.2` forwarding stubs, and host dispatch table (`host_gl.c`). |
| `frontend/` | `mdlinux`, the standalone Linux CLI runner with multi-program startup and Unix socket export. |
| `selftest/` | On-device M1 self-test script (`m1-selftest.sh`) and expected output. |
| `steam/` | Auxiliary shims used during Steam bring-up (`taskset`). |
| `tests/` | 27 C unit tests (`tests/unit/`), 8 freestanding guest ELF tests (`tests/guest/`), and 62 Python integration tests (`tests/test_native_*.py`). |
| `tools/` | Unprivileged cross-toolchain setup (`host-toolchain.sh`) and X11 session recorder (`session.py`). |
| `docs/` | Architecture deep dive, full syscall table, and embedding guide. |
| `site/` | Static project site deployed to GitHub Pages. |

## Security note

Pinguin executes guest code inside the host process address space with JIT enabled. It is a compatibility layer, not a security sandbox. See [SECURITY.md](SECURITY.md) before running untrusted binaries or reporting vulnerabilities.

## Contributing

Bug reports, syscall implementations, iOS hardware test logs, and documentation fixes are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md) for build requirements, coding conventions, and test instructions.

## License

Licensed under the [Apache License, Version 2.0](LICENSE). See [NOTICE](NOTICE) for attribution details.
