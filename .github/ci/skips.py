"""Reads the logs of tests/matrix.py's runs (build/matrix/MODE-SUITE.log, unittest -v), writes each run's result and
every skipped test with its reason to the job summary, and fails on a skip not listed here: a file missing on the runner
must not pass for a green run.

    python3 .github/ci/skips.py MODE SUITE...
"""
import os
import re
import sys
from pathlib import Path

LOGS = Path(__file__).resolve().parents[2] / "build/matrix"
# Skips the runner cannot avoid. FMOD Ex and Tomb Raider are a game's files, which cannot be downloaded; the phone's
# simulated page size skips two placement checks by design; the engine retired the CEF renderer test.
EXPECTED = ("no Steam runtime or no PINGUIN_FMODEX", "no PINGUIN_TOMBRAIDER install, Steam runtimes or bundled Mesa",
            "a simulated page size keeps the host's placement", "this engine runs a fork without exec in reply turns")
TEST = re.compile(r"^(test\w*) \(([\w.]+)\)")
SKIP = re.compile(r"\.\.\. skipped '(.*)'$")


def main(mode, suites):
    lines, unexpected = [f"### {mode}: {' '.join(suites)}", ""], 0
    for suite in suites:
        log = LOGS / f"{mode}-{suite}.log"
        if not log.exists():
            lines.append(f"- **{suite}**: no log")
            continue
        text = log.read_bytes().decode(errors="replace").splitlines()
        result = " ".join(l for l in text[-3:] if l.startswith(("OK", "FAILED", "Ran")))
        lines.append(f"- **{suite}**: {result or 'did not finish'}")
        test = "?"
        for line in text:
            if match := TEST.match(line):
                test = match[2]
            if match := SKIP.search(line):
                known = any(match[1].startswith(reason) for reason in EXPECTED)
                unexpected += not known
                lines.append(f"  - skipped{'' if known else ' (unexpected)'}: `{test}`: {match[1]}")
    summary = "\n".join(lines) + "\n"
    print(summary)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as out:
            out.write(summary)
    if unexpected:
        print(f"{unexpected} unexpected skips", file=sys.stderr)
    return 1 if unexpected else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2:]))
