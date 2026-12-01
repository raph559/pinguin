#!/bin/bash
# Runs in the pinguin-x86root image (build-x86root.sh): copies the libraries of the packages Pinguin's x86 root is made
# of into /out/root, writes its ld.so cache, checks that every program and library in /verify (if mounted) finds what
# it needs there, and packs it as /out/x86root.tar for the user $OWNER.
set -euo pipefail
PACKAGES="libc6 libgcc-s1 libstdc++6 zlib1g libx11-6 libxext6 libxcursor1 libxrandr2 libxxf86vm1 libxrender1 libxi6
          libxtst6 libxfixes3 libxcb1 libxau6 libxdmcp6 libbsd0 libmd0 libasound2t64 libfreetype6 libfontconfig1
          libexpat1 libpng16-16t64 libbrotli1 libbz2-1.0 libuuid1"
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
# Each package's copyright and license notice goes with its files.
for package in $PACKAGES; do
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
