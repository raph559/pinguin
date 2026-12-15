#!/bin/bash
# On an arm64 runner: lays out ~/.cache/pinguin as tools/host-toolchain.sh and the suites expect it, from what the other
# jobs cached: the guest root with the X server and the window manager, Pinguin's release Mesa in it, the Khronos
# headers, vkcube, an ARM64 SDL 3, and with "x86" FEX and Steam's i386 libraries. Fails when anything is missing, so
# that no suite skips its tests for want of it.
set -euo pipefail
cache=$HOME/.cache/pinguin

# The runner's own AArch64 libraries stand in for the cross sysroot (PINGUIN_SYSROOT=/): host-toolchain.sh skips it,
# and finds no qemu or lld in it for env.sh, which the CI does not read.
mkdir -p "$cache/sysroot/usr/bin"
touch "$cache/sysroot/.complete"
bash tools/host-toolchain.sh

# EGL and GLES headers beside Vulkan's, from the runner's packages, as ci.yml takes them.
cp -r /usr/include/EGL /usr/include/GLES2 /usr/include/GLES3 /usr/include/KHR "$cache/khr/usr/include/"
# Pinguin's release Mesa at /opt/pinguin/mesa, where the app puts it.
mkdir -p "$cache/root/opt/pinguin/mesa"
tar -xf "$cache/mesa-pinguin-release.tar" -C "$cache/root/opt/pinguin/mesa"
# Ubuntu's ARM64 SDL 3, which has the GPU API.
sdl=$(mktemp -d)
dpkg-deb -x "$cache/downloads/libsdl3-0.deb" "$sdl"
cp -L "$sdl/usr/lib/aarch64-linux-gnu/libSDL3.so.0" "$cache/libSDL3.so.0"
rm -rf "$sdl"

need=(root/.complete root/opt/pinguin/.x11-complete root/opt/pinguin/Xtigervnc root/opt/pinguin/xdemineur
      root/opt/pinguin/glxgears root/usr/bin/matchbox-window-manager root/usr/bin/python3 root/usr/bin/bash
      root/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1 root/usr/lib/aarch64-linux-gnu/libvulkan.so.1
      root/usr/lib/aarch64-linux-gnu/libvulkan_lvp.so root/opt/pinguin/mesa/lib/dri/zink_dri.so
      vulkan-tools/usr/bin/vkcube x11-debs/mesa-utils-bin/usr/bin/es2gears_x11.aarch64-linux-gnu libSDL3.so.0
      khr/usr/include/vulkan/vulkan_core.h khr/usr/include/EGL/egl.h khr/usr/include/GLES2/gl2.h)
if [ "${1:-}" = x86 ]; then
    need+=(fex-pinguin-192/FEX fex-pinguin-192/FEXServer downloads/slr4/assembled/usr/lib/i386-linux-gnu/libc.so.6
           steamroot/home/deck/.local/share/Steam/ubuntu12_32/steam-runtime.tar.xz)
    python3 tools/fex/verify-build.py "$cache/fex-pinguin-192"
fi
missing=0
for path in "${need[@]}"; do
    [ -e "$cache/$path" ] || { echo "missing: ~/.cache/pinguin/$path" >&2; missing=1; }
done
[ "$missing" = 0 ]
echo "root $(du -sh "$cache/root" | cut -f1), $(cat "$cache/root/opt/pinguin/mesa/Mesa-source.txt" | head -n 1)"
df -h "$HOME" /tmp | tail -n +2
