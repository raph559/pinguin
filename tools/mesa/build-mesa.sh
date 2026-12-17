#!/usr/bin/env bash
# Builds a separate ARM64 Mesa GLX for Minecraft. Both present modes use this library.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
cache=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
version=26.0.8
sha256=caf1c0061a68e88dfa74967a7e780c0e85d65b6c4e334cd69095a5dc54ad78bc
name=mesa-$version.tar.xz
source_url=https://archive.mesa3d.org/$name
source_cache=$cache/mesa-pinguin
archive=$source_cache/$name
output=$cache/mesa-pinguin.tar
ubuntu_version=$version-1ubuntu0.3
ubuntu_sha256=fd7e379e86b8e4bc58b9910006ce4fce102722a9fb711f292c1d20b0301a77ff
ubuntu_name=mesa_$ubuntu_version.debian.tar.xz
# Launchpad keeps every upload's files; the archive drops a version once a newer one is published (404 for this one).
# A copy lies beside this script, as downloaded from there: Launchpad's librarian is down at times (502 and 503 for
# hours on 2026-12-17), and nothing else serves this version.
ubuntu_url=https://launchpad.net/ubuntu/+archive/primary/+sourcefiles/mesa/$ubuntu_version/$ubuntu_name
patches=()
case "${1:-}" in
    '') ;;
    --release)
        output=$cache/mesa-pinguin-release.tar
        patches=("$here"/patches/*.patch)
        ;;
    *) printf 'usage: %s [--release]\n' "${0##*/}" >&2; exit 2 ;;
esac

mkdir -p "$source_cache"
exec 9>"$source_cache/build.lock"
flock 9

fetch_source() {
    local url=$1 checksum=$2 target=$3 partial
    if test -f "$target"; then
        printf '%s  %s\n' "$checksum" "$target" | sha256sum -c -
        return
    fi
    partial=$(mktemp "$target.XXXXXX")
    curl --fail --location --retry 2 -o "$partial" "$url"
    printf '%s  %s\n' "$checksum" "$partial" | sha256sum -c -
    mv "$partial" "$target"
}
fetch_source "$source_url" "$sha256" "$archive"
if ((${#patches[@]})); then
    ubuntu_archive=$source_cache/$ubuntu_name
    # The copy in the repository first, once its SHA-256 matches; Launchpad only without it.
    if ! test -f "$ubuntu_archive" && test -f "$here/$ubuntu_name"; then
        printf '%s  %s\n' "$ubuntu_sha256" "$here/$ubuntu_name" | sha256sum -c -
        cp "$here/$ubuntu_name" "$ubuntu_archive"
    fi
    fetch_source "$ubuntu_url" "$ubuntu_sha256" "$ubuntu_archive"
fi

# The same files give the same key in any checkout: their names are hashed relative to the recipe.
key=$(cd "$here" && sha256sum Dockerfile aarch64.ini build-mesa.sh pinguin-async-present.patch "${patches[@]#"$here"/}" |
      sha256sum | cut -c1-16)
work=$source_cache/$key
mkdir -p "$work"
if ! test -d "$work/src"; then
    partial=$(mktemp -d "$work/src.XXXXXX")
    tar -xf "$archive" -C "$partial" --strip-components=1
    if ((${#patches[@]})); then
        tar -xf "$ubuntu_archive" -C "$partial"
        while read -r patch_name; do
            test -n "$patch_name" || continue
            patch --directory "$partial" --strip 1 --forward < "$partial/debian/patches/$patch_name"
        done < "$partial/debian/patches/series"
        for driver_patch in "${patches[@]}"; do
            patch --directory "$partial" --strip 1 --forward < "$driver_patch"
        done
    fi
    patch --directory "$partial" --strip 1 --forward < "$here/pinguin-async-present.patch"
    mv "$partial" "$work/src"
fi

docker build --platform linux/amd64 -t pinguin-mesa-build "$here"
docker run --rm --platform linux/amd64 --user "$(id -u):$(id -g)" \
    -v "$work:/work" -v "$here:/recipe:ro" -w /work pinguin-mesa-build bash -euc '
    if ! test -f out/build.ninja; then
        meson setup out src --cross-file /recipe/aarch64.ini --prefix=/opt/pinguin/mesa --libdir=lib \
            --buildtype=release -Dplatforms=x11 -Dgallium-drivers=zink,softpipe -Dvulkan-drivers= \
            -Dglx=dri -Dglvnd=enabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dgbm=enabled \
            -Dllvm=disabled -Dgallium-va=disabled -Dgallium-mediafoundation=disabled -Dvideo-codecs= \
            -Dspirv-tools=disabled -Dvalgrind=disabled -Dbuild-tests=false
    fi
    ninja -C out -j "$1"
    DESTDIR=/work/stage meson install -C out --no-rebuild --strip
    ' bash "${JOBS:-8}"

stage=$work/stage/opt/pinguin/mesa
test -e "$stage/lib/dri/zink_dri.so"
test -e "$stage/lib/libGLX_mesa.so.0"
cp "$work/src/docs/license.rst" "$stage/Mesa-license.rst"
# Mesa reads its per-program settings from share/drirc.d and then etc/drirc under its prefix, and says it cannot
# open the second when it is missing.
mkdir -p "$stage/etc"
printf '<?xml version="1.0"?>\n<driconf/>\n' > "$stage/etc/drirc"
printf 'Mesa %s\n%s\nSHA256 %s\nPatch: tools/mesa/pinguin-async-present.patch\n' \
    "$version" "$source_url" "$sha256" > "$stage/Mesa-source.txt"
if ((${#patches[@]})); then
    printf 'Ubuntu source patches: %s\nSHA256 %s\n' "$ubuntu_url" "$ubuntu_sha256" >> "$stage/Mesa-source.txt"
    for driver_patch in "${patches[@]}"; do
        printf 'Zink patch: tools/mesa/patches/%s\n' "${driver_patch##*/}" >> "$stage/Mesa-source.txt"
    done
fi
printf 'Build: GCC 15 ARM64 cross, Meson release, Zink and softpipe; GLX/GBM, no bundled Vulkan or LLVM.\n' \
    >> "$stage/Mesa-source.txt"
partial=$(mktemp "$output.XXXXXX")
tar --sort=name --mtime=@0 --owner=1000 --group=1000 -cf "$partial" -C "$stage" lib share etc Mesa-license.rst Mesa-source.txt
mv "$partial" "$output"
printf '%s\n' "$output"
