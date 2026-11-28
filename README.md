# Pinguin

Pinguin runs ARM64 Linux programs on iPhone and iPad without a virtual machine. Guest code is copied, nearly
unchanged, into JIT memory and runs on the CPU. The layer rewrites what cannot run in place, such as system calls,
the thread register, x18 and PC-relative instructions. It also implements the Linux kernel interface over Darwin:
processes with fork, threads, signals, files, sockets, SysV IPC and a synthesized `/proc`.

Pinguin needs JIT. iOS grants it to development-signed apps when a debugger attaches (StikDebug), so Pinguin is
distributed by sideloading only. It started as the native engine of Pinguin, which embeds it to run Steam's ARM64
Linux client.

## Status

- **iPhone 16 Pro, iOS 27.2.1:** the M1 self-test passes 12 of 14 checks:
  - bash, coreutils, pipelines and command substitution;
  - fork, signals and files.
- **Python:** Ubuntu's `python3` is not position-independent, and iOS reserves the first 4 GiB of the address
  space, so it cannot load yet.
- **On the PC test host:**
  - **X11:** Xtigervnc and X11 clients run.
  - **OpenGL ES:** it reaches the host GL through hostcalls (ANGLE on Metal on iOS).
  - **Steam:** the ARM64 client updates itself and starts its web helper (Chromium).
- **Validation:** none of this is device-validated yet.

## Layout

- `core/` — translator, dispatcher and the Linux system call implementation.
- `host/` — the Darwin and Linux host backends: JIT memory, faults, the thread register.
- `include/mdnative.h` — the embedding API: `md_native_run`, `md_native_connect_unix`, `md_native_set_hostcalls`.
- `gl/` — guest `libEGL`/`libGLESv2` forwarding and the host table for them.
- `frontend/` — `mdlinux`, a command-line runner for the Linux test host.
- `tests/` — unit tests and Python integration tests.
- `tools/` — host toolchain setup and a session recorder for bring-up.

## Building and testing on a Linux host

The tests run AArch64 guests under `mdlinux` with qemu-user, on any Linux (WSL works):

```sh
bash tools/host-toolchain.sh          # sysroot, qemu-user and a guest root, without root privileges
. ~/.cache/pinguin-native/env.sh
make all
make check                            # unit tests
cd tests && python3 -m unittest discover -p 'test_native_*.py'
```

`MD_NATIVE_PAGE_SIZE=16384` makes the layer behave as on iOS, which uses 16 KiB pages.

## License

Private for now; the license is to be decided before any publication.
