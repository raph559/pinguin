# Cross-builds FEX for ARM64 Linux with the toolchain Steam's FEX-2607 was built with (Debian trixie: clang 19, LLD 19,
# GCC 14's libstdc++), on an x86-64 PC.
FROM debian:trixie
RUN dpkg --add-architecture arm64 && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        clang-19 lld-19 llvm-19 cmake ninja-build python3 git ca-certificates pkg-config file \
        libc6-dev:arm64 libstdc++-14-dev:arm64 libgcc-14-dev:arm64 linux-libc-dev:arm64 \
    && rm -rf /var/lib/apt/lists/*
