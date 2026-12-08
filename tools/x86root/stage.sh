#!/bin/bash
# Runs in the pinguin-x86root image (build-x86root.sh): copies the libraries of the packages Pinguin's x86 root is made
# of into /out/root, and the x86 tests' programs into its /opt/tests, writes its ld.so cache, runs the tests' programs,
# checks that every program and library in /verify (if mounted) finds what it needs there, and packs it as
# /out/x86root.tar for the user $OWNER.
set -euo pipefail
PACKAGES="libc6 libgcc-s1 libstdc++6 zlib1g libicu76 libx11-6 libxext6 libxcursor1 libxrandr2 libxxf86vm1 libxrender1 libxi6
          libxtst6 libxfixes3 libxcb1 libxau6 libxdmcp6 libbsd0 libmd0 libasound2t64 libfreetype6 libfontconfig1
          libexpat1 libpng16-16t64 libbrotli1 libbz2-1.0 libuuid1"
# The programs the app's x86 tests run when Steam's Linux runtime is not installed (ios/Engine/PinguinEngine.m). They
# go in a folder of their own with the libraries they need beyond the ones above and Python's standard library, so the
# x86 programs that run with this root (Java, Minecraft) find exactly what they found before. vkcube and vulkaninfo
# load libvulkan.so.1 when they run, and FEX's Vulkan thunk stands in for it.
TOOLS=/opt/tests
TOOL_PROGRAMS="/usr/bin/bash /usr/bin/uname /usr/bin/openssl /usr/bin/python3.13 /usr/bin/vkcube /usr/bin/vulkaninfo"
TOOL_PACKAGES="bash coreutils openssl python3.13-minimal libpython3.13-minimal vulkan-tools"
R=/out/root
rm -rf "$R" /out/x86root.tar
mkdir -p "$R"
# A package's files are listed under /lib or /usr/lib; with /lib a link to usr/lib, each lands at its real place.
for package in $PACKAGES; do dpkg -L "$package:amd64"; done | sort -u | while read -r path; do
    case "$path" in
        /lib/*|/lib64/*|/usr/lib/*|/usr/lib64/*) ;;
        *) continue ;;
    esac
    case "$path" in
        */gconv/*|*/gconv|*/audit/*|*/audit) continue ;;
    esac
    [ -d "$path" ] && [ ! -L "$path" ] && continue
    real="$(readlink -f "$(dirname "$path")")/$(basename "$path")"
    mkdir -p "$R$(dirname "$real")"
    cp -a "$real" "$R$real"
done
mkdir -p "$R$TOOLS/bin" "$R$TOOLS/lib"
: > /tmp/tool-packages
for program in $TOOL_PROGRAMS; do
    cp -L "$program" "$R$TOOLS/bin/"
    # Each library the root does not have, under the name programs ask for, and its package, for the notice.
    ldd "$program" | awk '$3 ~ /^\// {print $1, $3}' | while read -r soname path; do
        [ -e "$R/usr/lib/x86_64-linux-gnu/$soname" ] && continue
        real=$(readlink -f "$path")
        cp "$real" "$R$TOOLS/lib/$soname"
        dpkg -S "*/${real##*/}" | cut -d: -f1 >> /tmp/tool-packages
    done
done
ln -s python3.13 "$R$TOOLS/bin/python3"
# Python finds its library next to its program: /opt/tests/lib/python3.13. Debian's link to /etc's sitecustomize.py
# is left out, with nothing at its end in this root.
dpkg -L libpython3.13-minimal:amd64 | grep "^/usr/lib/python3.13/" | while read -r path; do
    [ -f "$path" ] && [ ! -L "$path" ] || continue
    mkdir -p "$R$TOOLS/lib/$(dirname "${path#/usr/lib/}")"
    cp "$path" "$R$TOOLS/lib/${path#/usr/lib/}"
done
TOOL_PACKAGES="$TOOL_PACKAGES $(sort -u /tmp/tool-packages | tr '\n' ' ')"
# Each package's copyright and license notice goes with its files.
for package in $PACKAGES $TOOL_PACKAGES; do
    listed=$(dpkg -L "$package:amd64")
    doc=$(grep -m1 "^/usr/share/doc/.*/copyright$" <<< "$listed" || true)
    # Some packages' doc folder is a link to the one of the package they come from (libgcc-s1: gcc-14-base).
    [ -z "$doc" ] && [ -f "/usr/share/doc/$package/copyright" ] && doc="/usr/share/doc/$package/copyright"
    if [ -z "$doc" ]; then echo "FAIL: no copyright file for $package"; exit 1; fi
    mkdir -p "$R/usr/share/doc/$package"
    cp -L "$doc" "$R/usr/share/doc/$package/copyright"
done
ln -s usr/lib "$R/lib"
ln -s usr/lib64 "$R/lib64"
mkdir -p "$R/etc/ld.so.conf.d"
cp /etc/ld.so.conf "$R/etc/"
cp /etc/ld.so.conf.d/x86_64-linux-gnu.conf "$R/etc/ld.so.conf.d/"
ldconfig -r "$R"
# The tests' programs find every library they link in the root, and run, as the tests run them.
for program in "$R$TOOLS"/bin/*; do
    if ! out=$(chroot "$R" /lib64/ld-linux-x86-64.so.2 --library-path "$TOOLS/lib" --list "${program#$R}" 2>&1) ||
       grep -q "not found" <<< "$out"; then
        echo "FAIL: ${program#$R} in the root:"; echo "$out"; exit 1
    fi
done
# Verify ICU shared libraries resolve cleanly through the root's ld.so.cache (required by .NET / CoreCLR).
for lib in /usr/lib/x86_64-linux-gnu/libicuuc.so.76 /usr/lib/x86_64-linux-gnu/libicui18n.so.76; do
    if ! out=$(chroot "$R" /lib64/ld-linux-x86-64.so.2 --list "$lib" 2>&1) ||
       grep -q "not found" <<< "$out"; then
        echo "FAIL: $lib in the root:"; echo "$out"; exit 1
    fi
done
env -i PATH="$TOOLS/bin" LD_LIBRARY_PATH="$TOOLS/lib" /usr/sbin/chroot "$R" "$TOOLS/bin/bash" -c \
    'echo "bash $BASH_VERSION, $(uname -sm), $(openssl version)"; python3 -c "import sys; print(\"python\", sys.version.split()[0], sys.prefix)"'
if [ -d /verify ]; then
    mkdir -p "$R/verify"
    cp -a /verify/. "$R/verify/"
    missing=0
    # Their own libraries find each other as when the program runs (Java's through its launcher's search path).
    path=$(find "$R/verify" -name "*.so*" -printf "%h\n" | sort -u | sed "s|^$R||" | paste -sd:)
    while read -r file; do
        if ! out=$(chroot "$R" /lib64/ld-linux-x86-64.so.2 --library-path "$path" --list "${file#$R}" 2>&1); then
            echo "cannot list ${file#$R}: $out"
            missing=1
            continue
        fi
        if echo "$out" | grep -q "not found"; then
            echo "${file#$R}:"; echo "$out" | grep "not found"
            missing=1
        fi
    done < <(find "$R/verify" -type f \( -name "*.so*" -o -perm -u+x \) | sort)
    rm -rf "$R/verify"
    [ "$missing" = 0 ] && echo "verify: every listed library is found"
fi
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 -C "$R" -cf /out/x86root.tar .
chown "$OWNER" /out/x86root.tar
rm -rf "$R"
du -h /out/x86root.tar
