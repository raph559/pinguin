#!/bin/bash
# Prepares, without root, the AArch64 Linux cross toolchain, qemu-user, the Khronos headers and, when its
# image is in $port_cache (tools/guest-root/build-guest-root.sh builds it), the guest root the Python integration
# tests run in.
set -euo pipefail

base=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
port_cache=$base/downloads
runtime="$port_cache/ubuntu-26.04-pinguin.tar.zst"
packages=(qemu-user-static lld-18 libc6-arm64-cross libc6-dev-arm64-cross linux-libc-dev-arm64-cross
          libgcc-13-dev-arm64-cross libgcc-s1-arm64-cross)

mkdir -p "$base/debs" "$base/sysroot"
if [ ! -e "$base/sysroot/.complete" ]; then
    (cd "$base/debs" && apt-get download "${packages[@]}")
    for deb in "$base"/debs/*.deb; do
        dpkg-deb -x "$deb" "$base/sysroot"
    done
    touch "$base/sysroot/.complete"
fi

if [ ! -e "$base/root/.complete" ] && [ ! -f "$runtime" ]; then
    echo "No guest root image at $runtime: skipping the guest root. Only the Python integration tests need it;" >&2
    echo "build it with tools/guest-root/build-guest-root.sh, or point PINGUIN_ROOT at an AArch64 Ubuntu root." >&2
elif [ ! -e "$base/root/.complete" ]; then
    rm -rf "$base/root"
    mkdir -p "$base/root"
    tar -I zstd -xf "$runtime" -C "$base/root" --no-same-owner --no-same-permissions \
        --exclude='./dev/*' 2>"$base/root-extract.log" || true
    [ -x "$base/root/usr/bin/bash" ] || { echo "Guest root extraction failed; see $base/root-extract.log" >&2; exit 1; }
    mkdir -p "$base/root/tmp" "$base/root/dev/shm"
    touch "$base/root/.complete"
fi

# Vulkan's headers, which vk/ is generated from and compiled against: at least as new as MoltenVK, so that no
# function it has is missing from the guest's libvulkan.
if ! grep -qs "define VK_HEADER_VERSION 341" "$base/khr/usr/include/vulkan/vulkan_core.h"; then
    deb="$port_cache/libvulkan-dev_1.4.341.0-1_arm64.deb"
    sha=4c7f5476d82a6da08311d71fe3ae367271ca17c909374821e1cbc1b9c883d6ef
    if ! echo "$sha  $deb" | sha256sum --check --status 2>/dev/null; then
        mkdir -p "$port_cache"
        curl --fail --location --silent --show-error --output "$deb" \
            "http://ports.ubuntu.com/ubuntu-ports/pool/main/v/vulkan-loader/${deb##*/}"
        echo "$sha  $deb" | sha256sum --check --status
    fi
    dpkg-deb -x "$deb" "$base/khr"
fi

# Khronos's vkcube, from Ubuntu's arm64 vulkan-tools: the Vulkan window check.
if [ ! -x "$base/vulkan-tools/usr/bin/vkcube" ]; then
    deb="$port_cache/vulkan-tools_1.4.341.0+dfsg1-1_arm64.deb"
    sha=665b0fe968e584a26cdf634cf7031aa636c5b2f9c4f39ffc4397646812d1a722
    if ! echo "$sha  $deb" | sha256sum --check --status 2>/dev/null; then
        mkdir -p "$port_cache"
        curl --fail --location --silent --show-error --output "$deb" \
            "http://ports.ubuntu.com/ubuntu-ports/pool/universe/v/vulkan-tools/${deb##*/}"
        echo "$sha  $deb" | sha256sum --check --status
    fi
    dpkg-deb -x "$deb" "$base/vulkan-tools"
fi

# Mesa's x86-64 glxinfo and glxgears, from Ubuntu's mesa-utils-bin: the OpenGL check of an x86 program.
if [ ! -x "$base/mesa-utils-x86/usr/bin/glxgears.x86_64-linux-gnu" ]; then
    deb="$port_cache/mesa-utils-bin_9.0.0-2build1_amd64.deb"
    sha=4e42fc1a66d99522d50fbcade6c01ec66da7afce8931c4870fcd44c835bd4377
    if ! echo "$sha  $deb" | sha256sum --check --status 2>/dev/null; then
        mkdir -p "$port_cache"
        curl --fail --location --silent --show-error --output "$deb" \
            "http://archive.ubuntu.com/ubuntu/pool/universe/m/mesa-demos/${deb##*/}"
        echo "$sha  $deb" | sha256sum --check --status
    fi
    dpkg-deb -x "$deb" "$base/mesa-utils-x86"
fi

# The X server, Mines and Mesa's tools, in the guest root, from the same image's packages.
if [ -e "$base/root/.complete" ] && [ -f "$port_cache/display.deb" ] && [ ! -e "$base/root/opt/pinguin/.x11-complete" ]; then
    debs="$base/x11-debs"
    rm -rf "$debs"
    mkdir -p "$debs" "$base/root/opt/pinguin"
    for pkg in display mines mesa-utils-bin; do dpkg-deb -x "$port_cache/$pkg.deb" "$debs/$pkg"; done
    for pkg in matchbox-window-manager libmatchbox1 libpangoxft-1.0-0 libstartup-notification0 libxcb-util1                neverball neverball-data neverball-common libopenhmd0 libhidapi-libusb0 libsdl2-ttf-2.0-0 libvorbisfile3; do
        [ -f "$port_cache/$pkg.deb" ] && dpkg-deb -x "$port_cache/$pkg.deb" "$base/root"
    done
    install -m 755 "$debs/display/usr/bin/Xtigervnc" "$base/root/opt/pinguin/Xtigervnc"
    install -m 755 "$debs/mines/usr/games/xdemineur" "$base/root/opt/pinguin/xdemineur"
    install -m 755 "$debs/mesa-utils-bin/usr/bin/glxinfo.aarch64-linux-gnu" "$base/root/opt/pinguin/glxinfo"
    install -m 755 "$debs/mesa-utils-bin/usr/bin/glxgears.aarch64-linux-gnu" "$base/root/opt/pinguin/glxgears"
    touch "$base/root/opt/pinguin/.x11-complete"
fi

qemu=$(find "$base/sysroot/usr/bin" -name 'qemu-aarch64-static' -o -name 'qemu-aarch64' | head -n 1)
lld=$(find "$base/sysroot/usr" -path '*/bin/ld.lld' | head -n 1)
cat >"$base/env.sh" <<EOF
export PINGUIN_SYSROOT="$base/sysroot"
export PINGUIN_QEMU="$qemu"
export PINGUIN_LD="$lld"
export PINGUIN_ROOT="$base/root"
EOF
echo "Wrote $base/env.sh"
