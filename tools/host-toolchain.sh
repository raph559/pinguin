#!/bin/bash
# Prepares, without root, the AArch64 Linux cross toolchain, qemu-user and the
# guest root used by the native layer's host tests.
set -euo pipefail

base=${MD_NATIVE_CACHE:-$HOME/.cache/pinguin-native}
port_cache=${PINGUIN_CACHE:-$HOME/.cache/pinguin-port}
runtime="$port_cache/ubuntu-r1-rc5.tar.zst"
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

if [ ! -e "$base/root/.complete" ]; then
    [ -f "$runtime" ] || { echo "Missing $runtime; run python3 ios/tools/prepare.py first." >&2; exit 1; }
    rm -rf "$base/root"
    mkdir -p "$base/root"
    tar -I zstd -xf "$runtime" -C "$base/root" --no-same-owner --no-same-permissions \
        --exclude='./dev/*' 2>"$base/root-extract.log" || true
    [ -x "$base/root/usr/bin/bash" ] || { echo "Guest root extraction failed; see $base/root-extract.log" >&2; exit 1; }
    mkdir -p "$base/root/tmp"
    touch "$base/root/.complete"
fi

qemu=$(find "$base/sysroot/usr/bin" -name 'qemu-aarch64-static' -o -name 'qemu-aarch64' | head -n 1)
lld=$(find "$base/sysroot/usr" -path '*/bin/ld.lld' | head -n 1)
cat >"$base/env.sh" <<EOF
export MD_SYSROOT="$base/sysroot"
export MD_QEMU="$qemu"
export MD_LD="$lld"
export MD_ROOT="$base/root"
EOF
echo "Wrote $base/env.sh"
