#!/bin/bash
# Runs the M1 self-test inside the guest root an IPA carries, through pinguin-linux on the Linux host, before the IPA goes
# to a device: a library or file missing from NativeRoot.tar fails here instead of on the phone.
# usage: ios/tools/check_root.sh APP.ipa [page size, default 16384]
set -euo pipefail
ipa=$1
page=${2:-16384}
here=$(cd "$(dirname "$0")/../.." && pwd)
. "${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}/env.sh"
make -s -C "$here" build/linux/pinguin-linux
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for archive in NativeRoot.tar NativeExtras.tar; do
    unzip -q -p "$ipa" "Payload/Pinguin.app/$archive" | tar -xf - -C "$work"
done
mkdir -p "$work/tmp" "$work/home/deck" "$work/proc" "$work/dev/shm"
out=$(PINGUIN_NATIVE_PAGE_SIZE=$page timeout 900 "$PINGUIN_QEMU" -L "$PINGUIN_SYSROOT/usr/aarch64-linux-gnu" "$here/build/linux/pinguin-linux" \
      --root "$work" --cwd /home/deck -- /usr/bin/bash /opt/pinguin/m1-selftest.sh 2>&1 | sed 's/^PINGUIN //')
echo "$out" | grep -E '^(PASS|FAIL|TIME) '
fails=$(echo "$out" | grep -c '^FAIL ' || true)
passes=$(echo "$out" | grep -c '^PASS ' || true)
echo "root check: $passes passed, $fails failed (page size $page)"
[ "$fails" = 0 ] && [ "$passes" -gt 0 ]
