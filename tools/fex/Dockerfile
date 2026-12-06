# Cross-builds FEX for ARM64 Linux with the toolchain Steam's FEX-2607 was built with (Debian trixie: clang 19, LLD 19,
# GCC 14's libstdc++), on an x86-64 PC. The thunk libraries need more: libclang for FEX's generator (thunkgen, built
# for this PC), the x86-64 libraries' headers for the guest side (built for this PC's architecture too) and the ARM64
# ones for the host side.
FROM debian:trixie
RUN dpkg --add-architecture arm64 && dpkg --add-architecture i386 && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        clang-19 lld-19 llvm-19 cmake ninja-build python3 git ca-certificates pkg-config file \
        libc6-dev:arm64 libstdc++-14-dev:arm64 libgcc-14-dev:arm64 linux-libc-dev:arm64 \
        libc6-dev:i386 libstdc++-14-dev:i386 libgcc-14-dev:i386 linux-libc-dev:i386 \
        clang lld libclang-19-dev llvm-19-dev libssl-dev libc6-dev libstdc++-14-dev libgcc-14-dev \
        libgl-dev libegl-dev libx11-dev libxcb1-dev libxrandr-dev libxrender-dev libdrm-dev libasound2-dev libvulkan-dev \
        libwayland-dev \
        libgl-dev:i386 libegl-dev:i386 libx11-dev:i386 libxcb1-dev:i386 libxrandr-dev:i386 libxrender-dev:i386 \
        libdrm-dev:i386 libvulkan-dev:i386 libwayland-dev:i386 \
        libgl-dev:arm64 libegl-dev:arm64 libx11-dev:arm64 libxcb1-dev:arm64 libxrandr-dev:arm64 libxrender-dev:arm64 \
        libdrm-dev:arm64 libasound2-dev:arm64 libvulkan-dev:arm64 \
    && rm -rf /var/lib/apt/lists/*
