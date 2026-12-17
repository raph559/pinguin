#!/bin/bash
# lab/run.sh OUT: the fast turn, second round. Whether the quadratic camera model's form or its fit is the limit (FGCPU_ORACLE=2:
# the model fitted to the motion the search can find), what compose can reach with each pixel's true pair (FGCPU_COMPOSE=3)
# and with the motion found read at p + delta, delta = (a + c) / 2 - p (FGCPU_COMPOSE=4), the true motion where both frames
# see the surface only (FGCPU_TRUE_ALL=2); fast-turn runs with and without depth.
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
at = "    uint2 end = uint2(field.get_width() - 1, field.get_height() - 1);\n    float2 p = float2(gid) + 0.5f;\n"
assert t.count(at) == 1
hook = """    if (labCompose != 0) {
        float2 lp = float2(gid) + 0.5f, lsize = float2(a.get_width(), a.get_height());
        float2 lfrom = float2(0.0f), lto = float2(0.0f);
        float lwb = -1.0f;
        int lgot = labPair(gid, lfrom, lto, lwb);
        if (lgot == 2) {
            float2 lm = lp + lfrom;
            float2 ld = float2(field.sample(bilinear, lm * 0.5f).xy());
            lfrom = lm - ld, lto = lm + ld, lwb = -1.0f;
        }
        if (lgot != 0) {
            half3 lca = a.sample(bilinear, lfrom).rgb(), lcb = b.sample(bilinear, lto).rgb();
            half lw = lwb < 0.0f ? borderWeightB(0.5f, lfrom, lto, lsize) : half(lwb);
            dest.write(half4(mix(lca, lcb, lw), half(1.0)), gid);
            return;
        }
    }
"""
t = t.replace(at, hook + at)
open(path, "w").write(t)
PY
clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$WORK" -o "$WORK/fg" "$WORK/fgcpu.cpp" -lpthread
summary() {
  python3 - "$1" <<'PY'
import re, sys
for line in open(sys.argv[1]):
    m = re.match(r"bench (\w+) \w+: (.*?); motion off by ([\d.]+) px where it shows, ([\d.]+)%", line)
    if m and m.group(1) != "scenes":
        r = dict((n, v) for n, v in re.findall(r"(\w+) ([\d.]+) \(repeat", m.group(2)))
        print(f"  {m.group(1):9} " + " ".join(f"{k} {r[k]:>6}" for k in ("all", "hud", "edges", "uncovered", "far", "moving"))
              + f"  off {m.group(3)} px ({m.group(4)}%)")
PY
}
run() {  # run TAG DETAIL ENV... -- ARGS...
  local tag=$1 detail=$2; shift 2
  echo "== $tag"
  env "$@" > "$OUT/bench-$tag.txt" 2> "$OUT/err-$tag.txt" || { cat "$OUT/err-$tag.txt"; exit 1; }
  summary "$OUT/bench-$tag.txt"
  if [ "$detail" = yes ]; then grep "^lab fastturn" "$OUT/bench-$tag.txt" | tr ';' '\n' | grep -v "^ *$"; grep "^fastturn" "$OUT/err-$tag.txt" || true; fi
}
F="$WORK/fg --bench"
run base yes FGCPU_LAB=1 FGCPU_CAMERA=1 $F --scenes fastturn,pan,strafe,walk
run base-nodepth yes FGCPU_LAB=1 $F --scenes fastturn --no-depth
run quad yes FGCPU_LAB=1 FGCPU_ORACLE=2 $F --scenes fastturn,pan,strafe,walk
run quad-nodepth yes FGCPU_LAB=1 FGCPU_ORACLE=2 $F --scenes fastturn --no-depth
run oracle-nodepth no FGCPU_ORACLE=1 $F --scenes fastturn --no-depth
run exact no FGCPU_COMPOSE=3 $F --scenes fastturn,pan
run shift no FGCPU_COMPOSE=4 $F --scenes fastturn,pan,strafe,walk
run shift-nodepth no FGCPU_COMPOSE=4 $F --scenes fastturn --no-depth
run shift-oracle no FGCPU_COMPOSE=4 FGCPU_ORACLE=1 $F --scenes fastturn
run shift-oracle-nodepth no FGCPU_COMPOSE=4 FGCPU_ORACLE=1 $F --scenes fastturn --no-depth
run shift-quad no FGCPU_COMPOSE=4 FGCPU_ORACLE=2 $F --scenes fastturn
run shift-quad-nodepth no FGCPU_COMPOSE=4 FGCPU_ORACLE=2 $F --scenes fastturn --no-depth
run trueboth no FGCPU_TRUE_ALL=2 $F --scenes fastturn,pan,strafe,walk
