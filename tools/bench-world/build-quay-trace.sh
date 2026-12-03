#!/bin/sh
set -eu
dest=${1:?usage: build-quay-trace.sh OUTPUT.jar}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/classes"
javac -source 8 -target 8 -XDignore.symbol.file=true -d "$work/classes" "$(dirname "$0")/QuayTrace.java"
printf 'Premain-Class: pinguin.bench.QuayTrace\n' > "$work/manifest"
jar cfm "$dest" "$work/manifest" -C "$work/classes" .
