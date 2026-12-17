#!/bin/bash
# lab/run.sh OUT: a HUD's see-through layer kept still, second round: edges counted only where the scene moves with the camera
# by HudMotion pixels or more, cells of 8x8 pixels. The whole bench with and without depth against the references; HudFrames
# 3 and HudMotion 8 beside.
set -e
OUT=$(realpath "$1")
build() {  # build NAME VARIANT
  local name=$1 variant=$2
  local dir=$(mktemp -d)
  cp tools/framegen/fgcpu.cpp tools/framegen/scenes.h tools/framegen/msl_shim.h "$dir"
  python3 tools/framegen/prep.py ios/Engine/FrameGen.m "$dir/framegen.inc"
  python3 - "$dir/framegen.inc" "$variant" <<'PY'
import sys
path, variant = sys.argv[1], sys.argv[2]
t = open(path).read()
line = "constant float HudEdge = 0.08f, HudSame = 0.3f, HudMargin = 0.01f, HudFrames = 2.0f, HudMotion = 4.0f;"
assert t.count(line) == 1
if variant == "frames3":
    t = t.replace(line, line.replace("HudFrames = 2.0f", "HudFrames = 3.0f"))
if variant == "motion8":
    t = t.replace(line, line.replace("HudMotion = 4.0f", "HudMotion = 8.0f"))
open(path, "w").write(t)
PY
  clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$dir" -o "$OUT/fg-$name" "$dir/fgcpu.cpp" -lpthread
}
build new new
build frames3 frames3
build motion8 motion8
summary() {
  python3 - "$1" "$2" <<'PY'
import json, re, sys
ref = json.load(open("tests/fixtures/framegen_bench.json"))[sys.argv[2]]
for line in open(sys.argv[1]):
    m = re.match(r"bench (\w+) \w+: (.*?); motion off by ([\d.]+) px", line)
    if m and m.group(1) != "scenes":
        r = dict((n, float(v)) for n, v in re.findall(r"(\w+) ([\d.]+) \(repeat", m.group(2)))
        cells = []
        for k in ("all", "hud", "overlay", "edges", "uncovered", "far", "flame", "moving"):
            was = ref.get(m.group(1), {}).get(k)
            flag = "" if was is None else ("!" if r[k] > was * 1.05 + 0.1 else ("+" if r[k] < was - 0.005 else " "))
            cells.append(f"{k} {r[k]:6.2f}{flag}")
        print(f"  {m.group(1):9} " + " ".join(cells))
PY
}
run() {  # run TAG REFKEY BINARY ARGS...
  local tag=$1 key=$2; shift 2
  echo "== $tag (against \"$key\"; ! past the tolerance, + better)"
  "$@" > "$OUT/bench-$tag.txt" 2> "$OUT/err-$tag.txt" || { cat "$OUT/err-$tag.txt"; exit 1; }
  summary "$OUT/bench-$tag.txt" "$key"
}
run new "light 1" "$OUT/fg-new" --bench
run new-nodepth "light 1 no depth" "$OUT/fg-new" --bench --no-depth
run frames3 "light 1" "$OUT/fg-frames3" --bench
run motion8 "light 1" "$OUT/fg-motion8" --bench
rm -f "$OUT"/fg-*
