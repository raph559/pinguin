"""The test matrix to run before each push: every guest suite as on the PC, then as on the phone.

The phone's conditions are what PC runs missed before, bug after bug. Its 16 KiB pages (PINGUIN_NATIVE_PAGE_SIZE) apply
to every suite. Its empty low 4 GiB (PINGUIN_NATIVE_EMULATE_LOW4G) cannot: the test root's python3 is a fixed-address
build at 0x400000, which a host without low memory refuses, so the suites that check the aperture set it themselves
(x86 programs under FEX, tests/guest/low4g.c). Each suite runs in its own process with the mode's settings, which the
guests' pinguin-linux inherits.

    python3 tests/matrix.py                 # every mode and suite
    python3 tests/matrix.py phone           # one mode
    python3 tests/matrix.py phone mm fs     # some suites of it

Prints a line per run and a table at the end; exits 1 if any run failed. Each run's output is kept in
build/matrix/<mode>-<suite>.log.
"""
import os
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOGS = HERE.parent / "build/matrix"

MODES = {
    "pc": {},
    "phone": {"PINGUIN_NATIVE_PAGE_SIZE": "16384"},
}

# Guest suites, cheapest first. Each covers a class of what games need; the comment says which engine families.
SUITES = [
    "run",         # exec, binfmt for x86, /proc, ids, priorities: every game's start
    "mm",          # mmap, brk, the aperture, file-backed memory: .NET, Mono, Java heaps
    "fs",          # paths, links, fd behaviour: every game's loads
    "bash",        # fork, pipes, the frozen-parent deadlock: launch scripts, crash handlers, dbus
    "family",      # processes forked without exec side by side (PINGUIN_NATIVE_FAMILY): zygotes, renderers
    "signals",     # faults, altstacks, sigreturn: Mono/Unity GC stop-the-world, .NET
    "threads",     # clone, futex, per-thread nice
    "ipc",         # SysV and POSIX IPC: Source, Unity
    "net",         # sockets, the guest's AF_UNIX table: X11, dbus, Steam
    "devices",     # ALSA through the card, input devices: SDL2/SDL3 audio and controllers
    "robustness",  # hostile programs: bad stacks, huge maps
    "jit",         # code written at run time: FEX, Mono, .NET
    "x11",         # the X server, windows, the shown area
    "vk",          # Vulkan, zink on lavapipe, SDL3 GPU, frame dumps
    "gl",          # OpenGL through zink
    "x86",         # i386 and x86-64 programs under FEX with the aperture: what 32-bit games see
]


def run(mode, suite):
    env = {**os.environ, **MODES[mode], "PINGUIN_MATRIX_MODE": mode}
    LOGS.mkdir(parents=True, exist_ok=True)
    log = LOGS / f"{mode}-{suite}.log"
    started = time.monotonic()
    with open(log, "wb") as out:
        result = subprocess.run([sys.executable, "-m", "unittest", f"test_native_{suite}"], cwd=HERE, env=env,
                                stdout=out, stderr=subprocess.STDOUT, timeout=3600)
    seconds = time.monotonic() - started
    tail = log.read_bytes().decode(errors="replace").strip().splitlines()[-3:]
    summary = " ".join(line for line in tail if line.startswith(("OK", "FAILED", "Ran")))
    return result.returncode == 0, seconds, summary


def main(argv):
    modes = [a for a in argv if a in MODES] or list(MODES)
    suites = [a for a in argv if a in SUITES] or SUITES
    results = []
    for mode in modes:
        for suite in suites:
            ok, seconds, summary = run(mode, suite)
            results.append((mode, suite, ok, seconds, summary))
            print(f"{'ok  ' if ok else 'FAIL'} {mode:6} {suite:11} {seconds:6.0f} s  {summary}", flush=True)
    failed = [r for r in results if not r[2]]
    print(f"\n{len(results) - len(failed)} of {len(results)} runs passed"
          + ("" if not failed else "; failed: " + ", ".join(f"{m}/{s}" for m, s, *_ in failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
