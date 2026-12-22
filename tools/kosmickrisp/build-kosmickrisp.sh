#!/usr/bin/env bash
# Builds Mesa's KosmicKrisp Vulkan driver for iOS as vulkan_kosmickrisp.framework, in place of UTM's build.
#   1. Linux tools (mesa_clc, vtn_bindgen2, kk_clc) in Docker (Dockerfile): KosmicKrisp's internal shaders are OpenCL C
#      compiled at build time.
#   2. The driver, cross-compiled for arm64 iOS with the iOS SDK's clang (swiftly), using those tools.
# Output: $PINGUIN_NATIVE_CACHE/kosmickrisp/vulkan_kosmickrisp.framework (package.py takes it from there).
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
cache=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
commit=14a8017aafb87f471b43274912ca75947c04c6a1   # Mesa main, 2026-12-05
root=$cache/kosmickrisp
patches=("$here"/patches/*.patch)
key=$(cat "${patches[@]}" | sha256sum | cut -c1-12)   # the source tree: the commit and our patches
src=$root/src-${commit:0:12}-$key
out=$root/vulkan_kosmickrisp.framework

mkdir -p "$root"
exec 9>"$root/build.lock"
flock 9

if ! test -d "$src"; then
    partial=$(mktemp -d "$root/src.XXXXXX")
    git -C "$partial" init -q
    git -C "$partial" fetch -q --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git "$commit"
    git -C "$partial" checkout -q FETCH_HEAD
    for patch in "${patches[@]}"; do
        git -C "$partial" apply --verbose "$patch"
    done
    mv "$partial" "$src"
fi

# 1. Linux tools.
tools=$root/tools-${commit:0:12}
if ! test -x "$tools/bin/kk_clc"; then
    docker build --platform linux/amd64 -t pinguin-kosmickrisp-tools "$here"
    docker run --rm --platform linux/amd64 --user "$(id -u):$(id -g)" \
        -v "$src:/src:ro" -v "$root:/root-cache" -w /root-cache pinguin-kosmickrisp-tools bash -euc '
        build=/root-cache/tools-build
        if ! test -f $build/build.ninja; then
            meson setup $build /src --prefix=/root-cache/'"tools-${commit:0:12}"' --buildtype=release \
                -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers=kosmickrisp -Dglx=disabled -Degl=disabled \
                -Dgbm=disabled -Dllvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
                -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true -Dbuild-tests=false -Dvalgrind=disabled
        fi
        ninja -C $build -j '"${JOBS:-6}"' src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 src/kosmickrisp/clc/kk_clc
        mkdir -p /root-cache/'"tools-${commit:0:12}"'/bin
        cp $build/src/compiler/clc/mesa_clc $build/src/compiler/spirv/vtn_bindgen2 $build/src/kosmickrisp/clc/kk_clc \
            /root-cache/'"tools-${commit:0:12}"'/bin/'
fi
echo "tools: $(ls "$tools/bin" | tr '\n' ' ')"

# 2. The driver for iOS, in the same container (the tools link its LLVM), with the iOS SDK's clang mounted at its own
# path. Metal 4 needs iOS 26.
toolchain=$(ls -d "$HOME"/.local/share/swiftly/toolchains/* | sort -V | tail -1)
bundle=$(readlink -f "$HOME/.swiftpm/swift-sdks/darwin.artifactbundle")
sdk=$(readlink -f "$bundle/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk")
compiler="['$toolchain/usr/bin/clang', '-target', 'arm64-apple-ios26.0', '-isysroot', '$sdk']"
# platforms=macos: VK_USE_PLATFORM_METAL_EXT, without which vkGetMemoryMetalHandleEXT (zero-copy presentation) is not
# built. Its window system code is CAMetalLayer only, so it builds for iOS too.
options=(--buildtype=release -Db_ndebug=true -Dplatforms=macos -Dgallium-drivers= -Dvulkan-drivers=kosmickrisp
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled
    -Dmesa-clc=system -Dprecomp-compiler=system -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled
    -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dshader-cache=enabled)
options=${options[*]}
# The options go in the cross file too, so changing either sets the build up again.
cat > "$root/ios-arm64.ini" <<EOF
# meson options: $options
[binaries]
c = $compiler
cpp = ${compiler/clang\'/clang++\'}
objc = $compiler
objcpp = ${compiler/clang\'/clang++\'}
ar = '$toolchain/usr/bin/llvm-ar'
pkg-config = 'false'

[built-in options]
c_link_args = ['--ld-path=$bundle/toolset/bin/ld64.lld', '-mlinker-version=1115.7', '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'IOSurface']
cpp_link_args = ['--ld-path=$bundle/toolset/bin/ld64.lld', '-mlinker-version=1115.7', '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'IOSurface']
objc_link_args = ['--ld-path=$bundle/toolset/bin/ld64.lld', '-mlinker-version=1115.7', '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'IOSurface']

[properties]
needs_exe_wrapper = true

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
EOF
docker run --rm --platform linux/amd64 --user "$(id -u):$(id -g)" \
    -v "$src:/src:ro" -v "$root:/root-cache" -v "$toolchain:$toolchain:ro" -v "$bundle:$bundle:ro" \
    -e PATH="/root-cache/tools-${commit:0:12}/bin:/usr/bin:/bin" -e OPTIONS="$options" -e SRC="${src##*/}" \
    -w /root-cache pinguin-kosmickrisp-tools bash -euc '
    build=/root-cache/ios-build
    # Every source tree is mounted at /src and ninja goes by dates: back on an older tree, its files are older than the
    # objects of the last one, which would be kept. The build is made again when the tree changes.
    if ! test -f $build/build.ninja || ! cmp -s /root-cache/ios-arm64.ini $build/ios-arm64.ini.used ||
        test "$(cat $build/src.used 2>/dev/null)" != "$SRC"; then
        rm -rf $build
        meson setup $build /src --cross-file /root-cache/ios-arm64.ini $OPTIONS
    fi
    cp /root-cache/ios-arm64.ini $build/ios-arm64.ini.used
    printf "%s\n" "$SRC" > $build/src.used
    ninja -C $build -j '"${JOBS:-6}"' src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib'

dylib=$root/ios-build/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib
rm -rf "$out.partial"
mkdir -p "$out.partial"
cp "$dylib" "$out.partial/vulkan_kosmickrisp"
# The install name stays libvulkan_kosmickrisp.dylib: Pinguin dlopens the framework by path.
cat > "$out.partial/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleExecutable</key><string>vulkan_kosmickrisp</string>
	<key>CFBundleIdentifier</key><string>io.github.raph559.pinguin.kosmickrisp</string>
	<key>CFBundlePackageType</key><string>FMWK</string>
	<key>CFBundleShortVersionString</key><string>27.0.0</string>
	<key>CFBundleVersion</key><string>${commit:0:12}</string>
	<key>MinimumOSVersion</key><string>26.0</string>
</dict>
</plist>
EOF
printf '%s\n' "$commit" > "$out.partial/MESA_COMMIT"
rm -rf "$out"
mv "$out.partial" "$out"
ls -la "$out"
