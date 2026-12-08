#!/bin/bash
# Builds Pinguin's x86-64 root, the libraries x86 programs load without Steam's runtime (Java and Minecraft: glibc, X11's
# client libraries, ALSA, FreeType; games: ICU, xkbcommon, SDL2, OpenAL, GLU), from Debian trixie's packages
# (Dockerfile), and in its /opt/tests the programs the x86 tests run before Steam's runtime is installed (bash, uname,
# openssl, python3, vkcube, vulkaninfo). OpenGL and Vulkan are FEX's thunks to the ARM64 Mesa and Vulkan, not x86
# libraries. The archive lands in
# $PINGUIN_NATIVE_CACHE/x86root.tar (default ~/.cache/pinguin), where ios/tools/package.py takes it from.
# usage: build-x86root.sh [folder of x86 programs and libraries to check against it, e.g. a JRE and LWJGL's natives]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CACHE=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
WORK=$CACHE/x86root-build
mkdir -p "$WORK"
docker build -q -t pinguin-x86root "$HERE" > /dev/null
verify=()
if [ $# -gt 0 ]; then verify=(-v "$(cd "$1" && pwd):/verify:ro"); fi
docker run --rm -e OWNER="$(id -u):$(id -g)" -v "$WORK:/out" "${verify[@]}" pinguin-x86root bash /stage.sh
mv "$WORK/x86root.tar" "$CACHE/x86root.tar"
echo "$CACHE/x86root.tar"
