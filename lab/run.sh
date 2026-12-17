#!/bin/bash
# lab/run.sh OUT: tests/fixtures/framegen_bench.json recorded again from this branch's frame generation (the three bench
# tests with PINGUIN_FRAMEGEN_BENCH_RECORD=1), copied into OUT with the tests' output.
set -e
OUT=$(realpath "$1")
cp tests/fixtures/framegen_bench.json "$OUT/framegen_bench-before.json"
PINGUIN_FRAMEGEN_BENCH_RECORD=1 python3 tests/test_framegen_cpu.py -v \
  FrameGenBenchTests.test_the_scenes_with_the_lighting_pass_and_depth \
  FrameGenBenchTests.test_the_scenes_with_the_lighting_pass_alone \
  FrameGenBenchTests.test_the_scenes_without_it 2>&1 | tail -8
cp tests/fixtures/framegen_bench.json "$OUT/framegen_bench.json"
python3 - "$OUT/framegen_bench-before.json" "$OUT/framegen_bench.json" <<'PY'
import json, sys
a, b = json.load(open(sys.argv[1])), json.load(open(sys.argv[2]))
for key in sorted(b):
    for scene in sorted(b[key]):
        for region, value in sorted(b[key][scene].items()):
            old = a.get(key, {}).get(scene, {}).get(region)
            if old is None or abs(old - value) >= 0.005:
                print(f"{key:18} {scene:9} {region:10} {old} -> {value}")
PY
