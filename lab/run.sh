#!/bin/bash
# lab/run.sh OUT: the fast turn, sixth round: EdgeStill 0.04, and choose's check against no motion (a pixel matched badly
# along the motion found takes none where none matches clearly better) with a looser bound on how well none must match
# (0.006 now; verify15: 0.015; verify25: 0.025), for a HUD's overlay the camera's model now draws along with the scene.
set -e
OUT=$(realpath "$1")
build() {  # build NAME FRAMEGEN FGCPU VARIANT
  local name=$1 src=$2 cpp=$3 variant=$4
  local dir=$(mktemp -d)
  cp "$cpp" "$dir/fgcpu.cpp"
  cp tools/framegen/scenes.h tools/framegen/msl_shim.h "$dir"
  python3 tools/framegen/prep.py "$src" "$dir/framegen.inc"
  python3 - "$dir/framegen.inc" "$variant" <<'PY'
import sys
path, variant = sys.argv[1], sys.argv[2]
t = open(path).read()
def rep(a, b):
    global t
    assert t.count(a) == 1, a
    t = t.replace(a, b)
if variant != "old":
    head = "static inline float2 evalCamera(constant CameraModel &cm, float2 normUV) {\n"
    rep(head, head + "    if (labOracle) return labOracleFlow(normUV);\n")
for name, value in (("verify15", "0.015f"), ("verify25", "0.025f")):
    if variant == name:
        rep("        if (c0 < 0.006f && c0 < bestCost - 0.012f) best = float2(0.0f);\n",
            "        if (c0 < " + value + " && c0 < bestCost - 0.012f) best = float2(0.0f);\n")
open(path, "w").write(t)
PY
  clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$dir" -o "$OUT/fg-$name" "$dir/fgcpu.cpp" -lpthread
}
build new ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp new
build verify15 ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp verify15
build verify25 ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp verify25
summary() {
  python3 - "$1" <<'PY2'
import re, sys
for line in open(sys.argv[1]):
    m = re.match(r"bench (\w+) \w+: (.*?); motion off by ([\d.]+) px where it shows, ([\d.]+)%", line)
    if m and m.group(1) != "scenes":
        r = dict((n, v) for n, v in re.findall(r"(\w+) ([\d.]+) \(repeat", m.group(2)))
        print(f"  {m.group(1):9} " + " ".join(f"{k} {r[k]:>6}" for k in ("all", "hud", "overlay", "edges", "uncovered", "far", "flame", "moving"))
              + f"  off {m.group(3)} px")
PY2
}
run() {  # run TAG ENV... BINARY ARGS...
  local tag=$1; shift
  echo "== $tag"
  env "$@" > "$OUT/bench-$tag.txt" 2> "$OUT/err-$tag.txt" || { cat "$OUT/err-$tag.txt"; exit 1; }
  summary "$OUT/bench-$tag.txt"
  grep "^lab fastturn [0-9]*: true" -A0 "$OUT/bench-$tag.txt" | tr ';' '\n' | grep -E "cam16|final|sel" || true
  grep "^lab [a-z]* [0-9]*: models" "$OUT/bench-$tag.txt" | sed 's/ cam32.*cam16/ cam16/' || true
  grep "^fastturn" "$OUT/err-$tag.txt" || true
}
run new X=1 "$OUT/fg-new" --bench
run verify15 X=1 "$OUT/fg-verify15" --bench
run verify25 X=1 "$OUT/fg-verify25" --bench
run verify15-nodepth X=1 "$OUT/fg-verify15" --bench --no-depth
run verify25-nodepth X=1 "$OUT/fg-verify25" --bench --no-depth
rm -f "$OUT"/fg-*
