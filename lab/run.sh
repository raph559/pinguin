#!/bin/bash
# lab/run.sh OUT: the fast turn. Each level's motion against the truth (FGCPU_LAB), FarCost off, and two ceilings: the
# true motion in the field compose takes (FGCPU_TRUE_ALL), and the camera model replaced by the true motion
# (FGCPU_ORACLE, what a perfect camera model would give the search).
set -e
OUT=$(realpath "$1")
WORK=$(mktemp -d)
cp tools/framegen/fgcpu.cpp tools/framegen/scenes.h tools/framegen/msl_shim.h "$WORK"
python3 tools/framegen/prep.py ios/Engine/FrameGen.m "$WORK/framegen.inc"
python3 - "$WORK/framegen.inc" <<'PY'
import sys
path = sys.argv[1]
t = open(path).read()
head = "static inline float2 evalCamera(constant CameraModel &cm, float2 normUV) {\n"
assert t.count(head) == 1
t = t.replace(head, head + "    if (labOracle) return labOracleFlow(normUV);\n")
open(path, "w").write(t)
PY
grep -c "labOracleFlow" "$WORK/framegen.inc"
clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$WORK" -o "$WORK/fg" "$WORK/fgcpu.cpp" -lpthread
summary() {
  python3 - "$1" <<'PY'
import re, sys
for line in open(sys.argv[1]):
    m = re.match(r"bench (\w+) \w+: (.*?); motion off by ([\d.]+) px where it shows, ([\d.]+)%", line)
    if m:
        r = dict((n, v) for n, v in re.findall(r"(\w+) ([\d.]+) \(repeat", m.group(2)))
        print(f"{m.group(1):9} " + " ".join(f"{k} {r[k]:>6}" for k in ("all", "hud", "edges", "uncovered", "far", "moving"))
              + f"  off {m.group(3)} px ({m.group(4)}%)")
PY
}
run() {
  local tag=$1; shift
  echo "== $tag"
  env "$@" > "$OUT/bench-$tag.txt" 2> "$OUT/err-$tag.txt" || { cat "$OUT/err-$tag.txt"; exit 1; }
  summary "$OUT/bench-$tag.txt"
  grep "^lab fastturn" "$OUT/bench-$tag.txt" | head -2 | tr ';' '\n'
}
run base FGCPU_LAB=1 "$WORK/fg" --bench
run farcost0 FGCPU_LAB=1 FGCPU_FARCOST=0 "$WORK/fg" --bench
run nodepth FGCPU_LAB=1 "$WORK/fg" --bench --no-depth --scenes fastturn,pan
run trueall FGCPU_LAB=1 FGCPU_TRUE_ALL=1 "$WORK/fg" --bench --scenes fastturn,pan,strafe,walk
run oracle FGCPU_LAB=1 FGCPU_ORACLE=1 "$WORK/fg" --bench --scenes fastturn,pan,strafe,walk
run oracle-farcost0 FGCPU_LAB=1 FGCPU_ORACLE=1 FGCPU_FARCOST=0 "$WORK/fg" --bench --scenes fastturn
