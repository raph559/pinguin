#!/bin/bash
# Steam's runtimes for the x86 suite, from Valve's public images, where the suite reads them: Steam Linux Runtime 4 as a
# root at downloads/slr4/assembled (FEX's root for the i386 tests, its libraries under usr/lib/i386-linux-gnu), and the
# scout runtime archive the Steam client keeps in ubuntu12_32. Pinned versions, each checked against Valve's SHA-256.
set -euo pipefail
cache=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
slr4=4.0.20261021.265997
scout=1.0.20261021.266054
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

fetch() {  # url sha256 file
    curl --fail --location --retry 3 --silent --show-error --output "$3" "$1"
    echo "$2  $3" | sha256sum --check --status || { echo "SHA-256 mismatch: $1" >&2; exit 1; }
}

fetch "https://repo.steampowered.com/steamrt4/images/$slr4/com.valvesoftware.SteamRuntime.Platform-amd64%2Ci386-steamrt4-runtime.tar.gz" \
    91a2e384b0cc513e677f1b6227e64e27ff8f43fac7ee0624604896fa39c72240 "$work/slr4.tar.gz"
# Its files as /usr, its /usr/etc as /etc (ios/Engine/RuntimeRoot.c does the same on the phone), the merged-/usr links,
# and the i386 loader where i386 programs ask for it (/lib/ld-linux.so.2), which the image leaves out.
root=$cache/downloads/slr4/assembled
rm -rf "$root"
mkdir -p "$root/usr"
tar -xzf "$work/slr4.tar.gz" -C "$root/usr" --strip-components=1 files
mv "$root/usr/etc" "$root/etc"
for dir in bin sbin lib lib32 lib64; do
    if [ -e "$root/usr/$dir" ]; then ln -s "usr/$dir" "$root/$dir"; fi
done
if [ ! -e "$root/usr/lib/ld-linux.so.2" ]; then ln -s i386-linux-gnu/ld-linux.so.2 "$root/usr/lib/ld-linux.so.2"; fi
test -e "$root/lib/ld-linux.so.2" -a -e "$root/lib64/ld-linux-x86-64.so.2" -a -e "$root/bin/sh" ||
    { echo "runtime 4 has no loaders or shell where programs look for them" >&2; exit 1; }
i386=$root/usr/lib/i386-linux-gnu

scout_dir=$cache/steamroot/home/deck/.local/share/Steam/ubuntu12_32
mkdir -p "$scout_dir"
fetch "https://repo.steampowered.com/steamrt-images-scout/snapshots/$scout/steam-runtime.tar.xz" \
    c7b47b3bd84281c22f93ec865ca263c1a1bcb2eb74efafe6d2e722c800985904 "$scout_dir/steam-runtime.tar.xz"

for name in ld-linux.so.2 libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libsqlite3.so.0 libz.so.1 \
            libgcc_s.so.1; do
    test -e "$i386/$name" || { echo "runtime 4 has no i386 $name" >&2; exit 1; }
done
echo "runtime 4 $slr4: $(find "$i386" -type f | wc -l) files, $(du -sh "$i386" | cut -f1)," \
     "$(find "$i386" -xtype l | wc -l) dangling links; scout $scout: $(du -h "$scout_dir/steam-runtime.tar.xz" | cut -f1)"
