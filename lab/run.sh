#!/bin/bash
# lab/run.sh OUT: the camera model reading a turn or a free quadratic: the app's check (FrameGenCpuTests: random blocks
# moved as a whole) and the whole bench with and without depth against the references.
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
open(path, "w").write(t)
PY
  clang++ -std=c++20 -O2 -Wno-unknown-attributes -I "$dir" -o "$OUT/fg-$name" "$dir/fgcpu.cpp" -lpthread
}
build new new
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
python3 tests/test_framegen_cpu.py -v FrameGenCpuTests 2>&1 | grep -E "FAIL|ok$|^Ran|^OK|line=" | head -40 || true
"$OUT/fg-new" --check 1310x602 | tr ';' '\n' | grep -E "motion|patch" | head -20
run new "light 1" "$OUT/fg-new" --bench
run new-nodepth "light 1 no depth" "$OUT/fg-new" --bench --no-depth
rm -f "$OUT"/fg-*
