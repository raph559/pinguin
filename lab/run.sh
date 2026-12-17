#!/bin/bash
# lab/run.sh OUT: the fast turn, fifth round: a HUD's translucent overlay at the screen's edge, which the frame's turn now
# sweeps along with what comes into view. choose keeps a pixel whose motion's samples fall outside the frame still where
# no motion matches well (EdgeStill 0.02; edge0: off, as round four; edge04: 0.04); oobstill: the coarse levels' and the
# search's own tests for what stays still at the edge made looser too. The whole bench.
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
if variant == "edge0":
    rep("constant float EdgeStill = 0.02f;", "constant float EdgeStill = 0.0f;")
if variant == "edge04":
    rep("constant float EdgeStill = 0.02f;", "constant float EdgeStill = 0.04f;")
if variant == "oobstill":
    rep("        bool staticFG = ((fabs(best.d.x) + fabs(best.d.y)) < 10.0f) && (best.match < 0.015f);\n",
        "        bool staticFG = ((fabs(best.d.x) + fabs(best.d.y)) < 10.0f) && (best.match < 0.03f);\n")
    rep("        bool staticFG = ((fabs(cur.x) + fabs(cur.y)) < 10.0f) && (curM < 0.015f);\n",
        "        bool staticFG = ((fabs(cur.x) + fabs(cur.y)) < 10.0f) && (curM < 0.03f);\n")
    rep("    if ((gInA != gInB) && (p0.match > 0.010f)) {\n", "    if ((gInA != gInB) && (p0.match > 0.02f)) {\n")
open(path, "w").write(t)
PY
  clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$dir" -o "$OUT/fg-$name" "$dir/fgcpu.cpp" -lpthread
}
build new ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp new
build edge0 ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp edge0
build edge04 ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp edge04
build oobstill ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp oobstill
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
run new-nodepth X=1 "$OUT/fg-new" --bench --no-depth
run edge0 X=1 "$OUT/fg-edge0" --bench
run edge04 X=1 "$OUT/fg-edge04" --bench
run oobstill X=1 "$OUT/fg-oobstill" --bench
run oobstill-nodepth X=1 "$OUT/fg-oobstill" --bench --no-depth
rm -f "$OUT"/fg-*
