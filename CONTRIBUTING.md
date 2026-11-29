# Contributing to Pinguin

Thank you for your interest in Pinguin. Pinguin is a low-level AArch64 binary translation and Linux syscall compatibility layer, so changes should be small, verifiable, and backed by tests.

## Getting set up

You can build and test Pinguin on any x86_64 or ARM64 Linux machine (including WSL2) without root privileges.

### Minimal unit-test setup

Install `clang`, `lld`, `qemu-user-static`, and the Ubuntu/Debian `arm64` cross C library packages:

```sh
sudo apt-get install -y clang lld make qemu-user-static \
  libc6-arm64-cross libc6-dev-arm64-cross linux-libc-dev-arm64-cross \
  libgcc-13-dev-arm64-cross libgcc-s1-arm64-cross
```

Or run the unprivileged extractor script:

```sh
bash tools/host-toolchain.sh
. ~/.cache/pinguin-native/env.sh
```

### Building and testing

```sh
# Build runner, unit tests, and freestanding guest ELF binaries
make build/linux/mdlinux build/linux/unit guests

# Run the C unit tests
make check

# Run a single unit test by name
make check T=x18_preserved

# Test with iOS 16 KiB page semantics
MD_NATIVE_PAGE_SIZE=16384 make check
```

If you also have a guest rootfs configured (`MD_ROOT`) and Khronos headers (`MD_KHR`), build everything and run the Python integration suite:

```sh
make all
cd tests && python3 -m unittest discover -p 'test_native_*.py'
```

## Coding conventions

- **Language and warnings:** C11 (`-std=gnu11`) compiled with `-Wall -Wextra -Werror`. All changes must compile cleanly without warnings on both Linux (`host_linux.c`) and Darwin (`host_darwin.c`) paths.
- **Formatting:** Follow `.editorconfig` (4-space indentation for C, assembly, Python, and shell; tabs in `Makefile`; LF line endings).
- **Comments:** Keep comments short, factual, and focused on non-obvious platform constraints or ABI invariants (such as iOS 16 KiB pages, Darwin `x18`, or Linux/Chromium quirks). Avoid narrating obvious code.
- **Linux ABI constants:** Never mix host `<errno.h>`, `<fcntl.h>`, or `<sys/mman.h>` constants directly with guest values. Always use the `MD_*` definitions in `core/linux_abi.h` and the conversion helpers in `host/host.h`.
- **iOS page size:** iOS runs with 16 KiB hardware pages while AArch64 Linux binaries expect 4 KiB mapping granularity. Any change to memory mapping, ELF loading, or signal/fault handling must be tested with `MD_NATIVE_PAGE_SIZE=16384`.

## Adding a Linux syscall

1. Identify the AArch64 Linux syscall number (generic `asm-generic/unistd.h` ABI).
2. Add the handler in the appropriate `core/sys_*.c` module using `SYS(name)` and register it with `REG(nr, name)`.
3. Verify both Darwin (`host_darwin.c`) and Linux (`host_linux.c`) compatibility (especially struct layouts, flags, and `errno` translation).
4. Add a unit test in `tests/unit/` or an integration test in `tests/test_native_*.py`.
5. Update `docs/syscalls.md`.

## Regenerating GLES / EGL stubs

If you update `gl/gen.py` or the supported Khronos header set, regenerate the files under `gl/generated/`:

```sh
python3 gl/gen.py /path/to/khronos/include
```

Likewise for `vk/generated/`, from the directory holding `vulkan/vulkan_core.h`:

```sh
python3 vk/gen.py /path/to/khronos/include
```

## Pull request checklist

- `make check` passes under both default (4 KiB) and `MD_NATIVE_PAGE_SIZE=16384`.
- Relevant `tests/test_native_*.py` tests pass when touching syscall, VFS, process, signal, or GL code.
- No compiler warnings under `-Wall -Wextra -Werror`.
- Documentation in `docs/` updated if public APIs, syscalls, or environment variables changed.
- Commits have clear, factual messages describing what changed and why.
