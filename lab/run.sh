#!/bin/bash
# lab/run.sh OUT: the fast turn, third round, in the real kernels: the camera model's turn curvature tied to its shift by the
# field of view (60 degrees along by default), and compose reading each pixel's pair where the model's curved path puts it.
# The whole bench with and without depth; each alone (nobend: the fit alone; oldfit: the bend alone); other fields of view
# than the default, against the code before (lab/old, research/image-quality 895751bb).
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
if variant == "nobend":
    rep("    if (cam.conf > BendConf) p += cameraBend(cam, p, size) * (4.0f * s.at * (1.0f - s.at));\n", "")
if variant == "oldfit":
    rep("    const float ky = TurnTanY, kx = ky * float(W) / float(H), kxy = kx * ky;\n",
        "    const float ky = 0.0f, kx = 0.0f, kxy = 0.0f;\n")
open(path, "w").write(t)
PY
  clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$dir" -o "$OUT/fg-$name" "$dir/fgcpu.cpp" -lpthread
}
build new ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp new
build nobend ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp nobend
build oldfit ios/Engine/FrameGen.m tools/framegen/fgcpu.cpp oldfit
build old lab/old/FrameGen.m lab/old/fgcpu.cpp old
summary() {
  python3 - "$1" <<'PY'
import re, sys
for line in open(sys.argv[1]):
    m = re.match(r"bench (\w+) \w+: (.*?); motion off by ([\d.]+) px where it shows, ([\d.]+)%", line)
    if m and m.group(1) != "scenes":
        r = dict((n, v) for n, v in re.findall(r"(\w+) ([\d.]+) \(repeat", m.group(2)))
        print(f"  {m.group(1):9} " + " ".join(f"{k} {r[k]:>6}" for k in ("all", "hud", "overlay", "edges", "uncovered", "far", "moving"))
              + f"  off {m.group(3)} px")
PY
}
run() {  # run TAG ENV... BINARY ARGS...
  local tag=$1; shift
  echo "== $tag"
  env "$@" > "$OUT/bench-$tag.txt" 2> "$OUT/err-$tag.txt" || { cat "$OUT/err-$tag.txt"; exit 1; }
  summary "$OUT/bench-$tag.txt"
  grep "^lab fastturn" "$OUT/bench-$tag.txt" | tr ';' '\n' | grep -v "^ *$" || true
}
run new FGCPU_LAB=1 "$OUT/fg-new" --bench
run new-nodepth FGCPU_LAB=1 "$OUT/fg-new" --bench --no-depth
run nobend X=1 "$OUT/fg-nobend" --bench
run oldfit X=1 "$OUT/fg-oldfit" --bench
for fov in 0.8 1.4; do
  run old-fov$fov FGCPU_FOVY=$fov "$OUT/fg-old" --bench --scenes fastturn,pan,strafe,walk
  run new-fov$fov FGCPU_FOVY=$fov "$OUT/fg-new" --bench --scenes fastturn,pan,strafe,walk
done
rm -f "$OUT"/fg-*
