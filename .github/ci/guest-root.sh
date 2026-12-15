#!/bin/bash
# On an arm64 runner: builds the guest root image (tools/guest-root/build-guest-root.sh, Docker running arm64 natively)
# and downloads from the same Ubuntu release the packages tools/host-toolchain.sh adds to the root for the X11, OpenGL
# and Vulkan suites, under the names it reads, with Ubuntu's ARM64 SDL 3 for the SDL GPU test.
set -euo pipefail
cache=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
downloads=$cache/downloads

bash tools/guest-root/build-guest-root.sh

debs=$(mktemp -d)
docker run --rm -v "$debs:/out" ubuntu:26.04 bash -euc '
    apt-get update -qq
    cd /out
    apt-get download -qq tigervnc-standalone-server xdemineur mesa-utils-bin matchbox-window-manager libmatchbox1 \
        libpangoxft-1.0-0 libstartup-notification0 libxcb-util1 libsdl3-0
    chown -R "$1" /out' bash "$(id -u):$(id -g)"
for deb in "$debs"/*.deb; do
    package=$(dpkg-deb -f "$deb" Package)
    case "$package" in
        tigervnc-standalone-server) name=display ;;
        xdemineur) name=mines ;;
        *) name=$package ;;
    esac
    mv "$deb" "$downloads/$name.deb"
    printf '%-28s %s\n' "$package" "$(dpkg-deb -f "$downloads/$name.deb" Version)"
done
for name in display mines mesa-utils-bin matchbox-window-manager libmatchbox1 libpangoxft-1.0-0 \
            libstartup-notification0 libxcb-util1 libsdl3-0; do
    test -f "$downloads/$name.deb" || { echo "missing $name.deb" >&2; exit 1; }
done
ls -l "$downloads"
