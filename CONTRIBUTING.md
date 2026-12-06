# Contributing to Pinguin

Pinguin is a low-level AArch64 binary translator and Linux syscall layer, so keep changes small and back them with tests.

## Setup

Everything builds and runs on Linux, x86-64 or ARM64 (WSL2 works). `tools/host-toolchain.sh` downloads the cross sysroot, `lld`, qemu-user and the Khronos headers without root, into the cache directory the Makefile reads:

```sh
bash tools/host-toolchain.sh
```

You can also install the toolchain with apt, as CI does:

```sh
sudo apt-get install -y clang lld make qemu-user-static \
  libc6-arm64-cross libc6-dev-arm64-cross linux-libc-dev-arm64-cross \
  libgcc-13-dev-arm64-cross libgcc-s1-arm64-cross
```

Then add `PINGUIN_SYSROOT=/ PINGUIN_LD=/usr/bin/ld.lld PINGUIN_QEMU=qemu-aarch64-static` to the `make` commands below, the way `.github/workflows/ci.yml` does.

## Tests

```sh
make build/linux/pinguin-linux build/linux/unit guests   # runner, unit tests, freestanding guest ELFs
make check                                         # C unit tests
make check T=x18_preserved                         # one unit test, by name
PINGUIN_NATIVE_PAGE_SIZE=16384 make check               # with iOS's 16 KiB pages
```

The Python integration tests also need an AArch64 Ubuntu root filesystem in `PINGUIN_ROOT`. `tools/guest-root/build-guest-root.sh` builds one from Ubuntu 26.04's packages in Docker, and `tools/host-toolchain.sh` unpacks it to `~/.cache/pinguin/root`:

```sh
make all
cd tests && PINGUIN_ROOT=/path/to/root python3 -m unittest discover -p 'test_*.py'
```

## Code

- C11 (`-std=gnu11`) with `-Wall -Wextra -Werror`. A change has to compile without warnings for both Linux (`host/host_linux.c`) and Darwin (`host/host_darwin.c`). `python3 ios/tools/package.py --check` compiles the Darwin side (it needs the iOS SDK, see the README).
- Formatting follows `.editorconfig`: 4-space indents for C, assembly, Python and shell, tabs in the `Makefile`, LF line endings.
- Keep comments short, and write them for what the code can't show: platform constraints and ABI rules such as iOS's 16 KiB pages, `x18` on Darwin, or a Linux or Chromium quirk.
- Don't mix host `<errno.h>`, `<fcntl.h>` or `<sys/mman.h>` constants with guest values. Use the `PINGUIN_*` definitions in `core/linux_abi.h` and the conversion helpers in `host/host.h`.
- iOS has 16 KiB pages and AArch64 Linux programs expect 4 KiB mapping granularity, so test any change to memory mapping, ELF loading or signal and fault handling with `PINGUIN_NATIVE_PAGE_SIZE=16384`.

## Adding a syscall

Handlers live in `core/sys_*.c`. Write the handler with `SYS(name)` and register it with `REG(nr, name)`, using the AArch64 number from the generic `asm-generic/unistd.h` table. Check struct layouts, flags and `errno` translation against both `host/host_darwin.c` and `host/host_linux.c`. Add a unit test in `tests/unit/` or an integration test in `tests/test_native_*.py`, and list the syscall in `docs/syscalls.md`.

## Regenerating the GL and Vulkan stubs

After a change to `gl/gen.py` or to the Khronos headers it reads, regenerate `gl/generated/`:

```sh
python3 gl/gen.py /path/to/khronos/include
```

`vk/generated/` works the same way, from the directory that holds `vulkan/vulkan_core.h`:

```sh
python3 vk/gen.py /path/to/khronos/include
```

## Before opening a pull request

- `make check` passes with the default 4 KiB pages and with `PINGUIN_NATIVE_PAGE_SIZE=16384`.
- If you touched syscall, VFS, process, signal or GL code, the relevant `tests/test_native_*.py` tests pass.
- Nothing warns under `-Wall -Wextra -Werror`.
- `docs/` is updated if a public API, a syscall or an environment variable changed.
- Commit messages say what changed and why.
