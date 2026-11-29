#!/bin/sh
# Builds Godot 4.7.2's release export template for x86-64 Linux as a position-independent program, which Pinguin's
# "Godot game" session runs a Godot game's data on: a game's own program is the official engine at a fixed address
# iOS keeps unmapped. The source is the official release, with the default modules; only LTO and debug symbols are left
# out, and the option to run another file's data is left in. Ubuntu's compiler makes position-independent programs by
# default, where Godot's official builds do not.
#
# Needs an x86-64 Linux machine with g++, pkg-config, libstdc++'s static library and uv (for SCons). Takes a while.
# Copy the result to the phone with ios/tools/device.py --engine. Godot is MIT licensed (LICENSE.txt and
# COPYRIGHT.txt in its source): ship them with any copy of the engine you distribute.
set -e

version=4.7.2-stable
sha=a18ce0ccec3ecc40b0dd6c4f5132ca934e9fb7c2979717940ff32aee1eb35481
cache=${PINGUIN_CACHE:-$HOME/.cache/pinguin}/godot
mkdir -p "$cache"
cd "$cache"
if [ ! -d "godot-$version" ]; then
    curl --fail --location --silent --show-error --output "godot-$version.tar.xz" \
        "https://github.com/godotengine/godot/releases/download/$version/godot-$version.tar.xz"
    echo "$sha  godot-$version.tar.xz" | sha256sum --check --quiet
    tar -xf "godot-$version.tar.xz"
fi
cd "godot-$version"
command -v uvx >/dev/null || PATH="$HOME/.local/bin:$PATH"
# Templates refuse --main-pack unless path overrides are left in.
uvx scons platform=linuxbsd target=template_release arch=x86_64 lto=none debug_symbols=no disable_path_overrides=no \
    -j"$(nproc)"
binary=bin/godot.linuxbsd.template_release.x86_64
LC_ALL=C readelf -h "$binary" | grep -q "Type: *DYN" || { echo "$binary is not position independent" >&2; exit 1; }
cp "$binary" "$cache/godot-${version%-stable}.x86_64"
strip "$cache/godot-${version%-stable}.x86_64"
echo "Built $cache/godot-${version%-stable}.x86_64"
