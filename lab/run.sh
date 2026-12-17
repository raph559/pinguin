#!/bin/bash
# lab/run.sh OUT: a HUD's see-through layer as a mask spread by one block, with choose's still pixels at the frame's edge
# (EdgeStill 0.04; edge06, edge08, edge12 beside). The whole bench against the references.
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
for name, value in (("edge06", "0.06f"), ("edge08", "0.08f"), ("edge12", "0.12f")):
    if variant == name:
        assert t.count("constant float EdgeStill = 0.04f;") == 1
        t = t.replace("constant float EdgeStill = 0.04f;", "constant float EdgeStill = " + value + ";")
open(path, "w").write(t)
PY
  clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$dir" -o "$OUT/fg-$name" "$dir/fgcpu.cpp" -lpthread
}
build new new
build edge06 edge06
build edge08 edge08
build edge12 edge12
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
run edge06 "light 1" "$OUT/fg-edge06" --bench
run edge08 "light 1" "$OUT/fg-edge08" --bench
run edge12 "light 1" "$OUT/fg-edge12" --bench
run edge08-nodepth "light 1 no depth" "$OUT/fg-edge08" --bench --no-depth
rm -f "$OUT"/fg-*
