"""The test matrix: every guest suite as on the PC, then as on the phone.

The phone's conditions are what PC runs missed before, bug after bug. Its 16 KiB pages (PINGUIN_NATIVE_PAGE_SIZE) apply
to every suite. Its empty low 4 GiB (PINGUIN_NATIVE_EMULATE_LOW4G) cannot: the test root's python3 is a fixed-address
build at 0x400000, which a host without low memory refuses, so the suites that check the aperture set it themselves
(x86 programs under FEX, tests/guest/low4g.c). Each suite runs in its own process with the mode's settings, which the
guests' pinguin-linux inherits.

    python3 tests/matrix.py                 # every mode and suite
    python3 tests/matrix.py phone           # one mode
    python3 tests/matrix.py phone mm fs     # some suites of it
    python3 tests/matrix.py -j 1            # one run at a time, in PINGUIN_ROOT itself
    python3 tests/matrix.py --release       # with the long repeats kept for releases (PINGUIN_TESTS_RELEASE=1)

Before a push, run the suites of what changed in phone mode; the whole matrix runs after it, and before every release
with --release.

The tree is built first (make all guests). Runs then go side by side, the longest first, each in a lane with its own
copy of the root: suites write into it (X servers in its tmp, FEX in tmp/pinguin-fex, programs in opt/pinguin). The
copies are synced from PINGUIN_ROOT with rsync before the runs, under PINGUIN_MATRIX_LANES (/tmp/pinguin-matrix-UID by
default). Memory bounds the lanes: a run starts only while what the running ones used at their last run, and its own,
fit in the memory that was available at the start, less a reserve. -j sets the most lanes.

Prints a line per run as it ends and a summary at the end; exits 1 if any run failed. Each run's output is kept in
build/matrix/<mode>-<suite>.log, each test with its result or the reason it was skipped and the slowest at the end;
times and peak memory in build/matrix/runs.json.
"""
import argparse
import fcntl
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
NATIVE = HERE.parent
LOGS = NATIVE / "build/matrix"
RUNS = LOGS / "runs.json"
ROOT = Path(os.environ.get("PINGUIN_ROOT", Path.home() / ".cache/pinguin/root"))

MODES = {
    "pc": {},
    "phone": {"PINGUIN_NATIVE_PAGE_SIZE": "16384"},
}

# Guest suites. Each covers a class of what games need; the comment says which engine families.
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

RESERVE_MB = 768       # left to the rest of the machine (other sessions, the page cache the runs need)
UNKNOWN_MB = 1024      # a run's peak before one was measured
UNKNOWN_S = 120        # its time
TIMEOUT_S = 3600


def available_mb():
    with open("/proc/meminfo") as meminfo:
        for line in meminfo:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) // 1024
    return 0


def lanes_dir():
    # One set of lanes per tree and root, so two trees' matrices do not share copies.
    key = hashlib.sha1(f"{NATIVE}\n{ROOT}".encode()).hexdigest()[:10]
    return Path(os.environ.get("PINGUIN_MATRIX_LANES", f"/tmp/pinguin-matrix-{os.getuid()}")) / key


def sync_lanes(count):
    """Copies of the root, one per lane, synced from it; returns their paths. Holds a lock for the process's life."""
    base = lanes_dir()
    base.mkdir(parents=True, exist_ok=True)
    lock = open(base / "lock", "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        sys.exit(f"another matrix uses {base}")
    sync_lanes.lock = lock
    lanes = [base / f"lane{i}" for i in range(count)]
    started = time.monotonic()
    if shutil.which("rsync"):
        copies = [subprocess.Popen(["rsync", "-a", "--delete", f"{ROOT}/", f"{lane}/"]) for lane in lanes]
    else:
        for lane in lanes:
            shutil.rmtree(lane, ignore_errors=True)
        copies = [subprocess.Popen(["cp", "-a", str(ROOT), str(lane)]) for lane in lanes]
    if any(copy.wait() for copy in copies):
        sys.exit(f"could not copy {ROOT} to {base}")
    print(f"{count} lanes, copies of {ROOT} synced in {time.monotonic() - started:.0f} s", flush=True)
    return lanes


class Run:
    def __init__(self, mode, suite, known):
        self.mode, self.suite = mode, suite
        self.key = f"{mode}/{suite}"
        self.log = LOGS / f"{mode}-{suite}.log"
        last = known.get(self.key, {})
        self.expected_s = last.get("seconds", UNKNOWN_S)
        self.expected_mb = last.get("peak_mb", UNKNOWN_MB)
        if "seconds" not in last and self.log.exists():  # a log from before runs.json: its "Ran N tests in S s"
            ran = [line for line in self.log.read_bytes().decode(errors="replace").splitlines() if line.startswith("Ran ")]
            if ran and ran[-1].endswith("s"):
                self.expected_s = float(ran[-1].split(" in ")[-1][:-1])

    def start(self, root, release):
        env = {**os.environ, **MODES[self.mode], "PINGUIN_MATRIX_MODE": self.mode, "PINGUIN_ROOT": str(root)}
        if release:
            env["PINGUIN_TESTS_RELEASE"] = "1"
        self.out = open(self.log, "wb")
        self.started = time.monotonic()
        self.process = subprocess.Popen([sys.executable, "-m", "unittest", "-v", "--durations", "10",
                                         f"test_native_{self.suite}"],
                                        cwd=HERE, env=env, stdout=self.out, stderr=subprocess.STDOUT,
                                        start_new_session=True)
        self.root = root

    def poll(self):
        """True once the run has ended (its result set)."""
        pid, status, usage = os.wait4(self.process.pid, os.WNOHANG)
        if pid == 0:
            if time.monotonic() - self.started < TIMEOUT_S:
                return False
            os.killpg(self.process.pid, signal.SIGKILL)
            pid, status, usage = os.wait4(self.process.pid, 0)
        self.process.returncode = os.waitstatus_to_exitcode(status)
        self.out.close()
        self.seconds = time.monotonic() - self.started
        self.peak_mb = usage.ru_maxrss / 1024  # the largest process under it: pinguin-linux holds a run's guests
        tail = self.log.read_bytes().decode(errors="replace").strip().splitlines()[-3:]
        self.summary = " ".join(line for line in tail if line.startswith(("OK", "FAILED", "Ran")))
        self.ok = self.process.returncode == 0
        return True


def main(argv):
    parser = argparse.ArgumentParser(description="Runs the guest suites in each mode.")
    parser.add_argument("names", nargs="*", help="modes and suites (all of them by default)")
    parser.add_argument("-j", type=int, default=0, help="the most runs side by side (by memory by default)")
    parser.add_argument("--release", action="store_true", help="with the tests kept for releases")
    parser.add_argument("--no-build", action="store_true", help="do not build the tree first")
    args = parser.parse_args(argv)
    unknown = [name for name in args.names if name not in MODES and name not in SUITES]
    if unknown:
        parser.error("unknown mode or suite: " + ", ".join(unknown))
    modes = [a for a in args.names if a in MODES] or list(MODES)
    suites = [a for a in args.names if a in SUITES] or SUITES
    LOGS.mkdir(parents=True, exist_ok=True)
    if not args.no_build:
        subprocess.run(["make", "-s", "-C", str(NATIVE), "all", "guests"], check=True)

    known = json.loads(RUNS.read_text()) if RUNS.exists() else {}
    pending = sorted((Run(mode, suite, known) for mode in modes for suite in suites), key=lambda r: -r.expected_s)
    budget = available_mb() - RESERVE_MB
    most = args.j or max(1, min(len(pending), (os.cpu_count() or 2) // 2,
                                budget // max(1, min(r.expected_mb for r in pending))))
    roots = [ROOT] if most == 1 else sync_lanes(most)
    free, running, done = list(roots), [], []
    began = time.monotonic()
    while pending or running:
        for run in list(running):
            if run.poll():
                running.remove(run)
                free.append(run.root)
                done.append(run)
                print(f"{'ok  ' if run.ok else 'FAIL'} {run.mode:6} {run.suite:11} {run.seconds:6.0f} s "
                      f"{run.peak_mb:6.0f} MiB  {run.summary}", flush=True)
        # The longest run left starts when its memory fits beside the running ones' (alone, it always starts).
        if pending and free:
            run, used = pending[0], sum(r.expected_mb for r in running)
            if not running or (used + run.expected_mb <= budget and available_mb() >= RESERVE_MB + run.expected_mb // 2):
                pending.pop(0)
                run.start(free.pop(0), args.release)
                running.append(run)
        time.sleep(0.5)

    for run in done:
        known[run.key] = {"seconds": round(run.seconds), "peak_mb": round(run.peak_mb)}
    RUNS.write_text(json.dumps(known, indent=1, sort_keys=True) + "\n")
    failed = [r for r in done if not r.ok]
    print(f"\n{len(done) - len(failed)} of {len(done)} runs passed in {time.monotonic() - began:.0f} s, "
          f"{len(roots)} at most side by side"
          + ("" if not failed else "; failed: " + ", ".join(r.key for r in failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
