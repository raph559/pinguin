"""Splits tests/matrix.py's suites into groups of about the same length, one CI job per group and mode, and writes
them for GitHub's job matrices to $GITHUB_OUTPUT (stdout without it): x86=[{"mode", "name", "suites"}, ...] for the
groups with the x86 suite, which need FEX, and matrix=[...] for the others."""
import json
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests"))
from matrix import MODES, SUITES, UNKNOWN_S  # noqa: E402

# Seconds per suite in a PC run (tests/matrix.py's runs.json); a suite not listed counts as matrix.py's guess.
SECONDS = {"x86": 335, "bash": 290, "vk": 278, "x11": 187, "mm": 122, "threads": 88, "run": 76, "net": 60,
           "robustness": 53, "fs": 38, "signals": 36, "ipc": 12, "gl": 10, "jit": 2, "devices": 1}
GROUPS = 5

groups = [[] for _ in range(GROUPS)]
for suite in sorted(SUITES, key=lambda s: -SECONDS.get(s, UNKNOWN_S)):
    min(groups, key=lambda g: sum(SECONDS.get(s, UNKNOWN_S) for s in g)).append(suite)
jobs = [{"mode": mode, "name": group[0], "suites": " ".join(group)} for mode in MODES for group in groups if group]
lines = [f"matrix={json.dumps([j for j in jobs if 'x86' not in j['suites'].split()])}",
         f"x86={json.dumps([j for j in jobs if 'x86' in j['suites'].split()])}"]
if os.environ.get("GITHUB_OUTPUT"):
    with open(os.environ["GITHUB_OUTPUT"], "a") as out:
        print(*lines, sep="\n", file=out)
print(*lines, sep="\n")
