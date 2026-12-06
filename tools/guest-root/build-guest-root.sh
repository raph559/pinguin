#!/bin/bash
# Builds Pinguin's AArch64 Ubuntu root image from Ubuntu 26.04's packages (packages.txt) in Docker, as
# $PINGUIN_NATIVE_CACHE/downloads/ubuntu-26.04-pinguin.tar.zst, which tools/host-toolchain.sh unpacks.
# Docker has to run arm64 programs: on an x86 host, register qemu-aarch64 with binfmt_misc first (for example
# docker run --privileged --rm tonistiigi/binfmt --install arm64).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cache=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
output=$cache/downloads/ubuntu-26.04-pinguin.tar.zst
mkdir -p "$cache/downloads"
if ! docker run --rm --platform linux/arm64 ubuntu:26.04 true > /dev/null 2>&1; then
    echo "Docker cannot run arm64 programs here: register qemu-aarch64 with binfmt_misc first." >&2
    exit 1
fi
docker build --platform linux/arm64 -t pinguin-guest-root "$here"
container=$(docker create --platform linux/arm64 pinguin-guest-root)
trap 'docker rm -f "$container" > /dev/null' EXIT
partial=$(mktemp "$output.XXXXXX")
docker export "$container" | zstd -q -T0 -10 -o "$partial" -f
mv "$partial" "$output"
printf '%s\n' "$output"
