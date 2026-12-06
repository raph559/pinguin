import re
import time
import unittest

from native_helpers import BUILD, TempRoot, bash, build, run_guest


def stats(result):
    """Values from the "PINGUIN stats" line printed at exit when PINGUIN_NATIVE_STATS is set."""
    match = re.search(rb"PINGUIN stats (.*)", result.stderr)
    return dict(item.split("=") for item in match.group(1).decode().split()) if match else {}


class RobustnessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_guests_are_position_independent(self):
        # iOS reserves the low 4 GiB (__PAGEZERO), so fixed low addresses cannot be mapped there.
        for name in ("hello_static", "segv", "x18probe", "smc", "lsdir"):
            header = (BUILD / "guest" / name).read_bytes()[:18]
            self.assertEqual(int.from_bytes(header[16:18], "little"), 3, name)  # ET_DYN

    def test_many_commands(self):
        result = bash("for i in $(seq 120); do /usr/bin/true; done; echo ok", host_env={"PINGUIN_NATIVE_STATS": "1"}, timeout=900)
        self.assertEqual(result.stdout, b"ok\n", result.stderr)
        # Ended processes give their memory back: what remains is bash's own working set.
        self.assertLess(int(stats(result).get("mapped_peak_mib", "99999")), 2048, result.stderr)
        self.assertLess(int(stats(result).get("mapped_mib", "99999")), 256, result.stderr)

    def test_code_that_loses_access_stops_running(self):
        root = TempRoot()
        try:
            target = root.path / "noexec"
            target.write_bytes((BUILD / "guest/noexec").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/noexec"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 128 + 11, result.stderr)

    def test_returns_stay_in_translated_code(self):
        # Returns and indirect calls hit pinguin_lookup's table; a block that lost its slot used to miss on every call,
        # 4.5 million dispatcher exits here (about 100 per translated block), and the table is now refilled.
        code = "import json; [json.dumps({'a': [i, str(i)]}) for i in range(50000)]; print(1)"
        result = run_guest(["/usr/bin/python3", "-c", code], host_env={"PINGUIN_NATIVE_STATS": "1"}, timeout=900)
        self.assertEqual(result.stdout, b"1\n", result.stderr)
        values = stats(result)
        self.assertLess(int(values.get("lookups", "999999999")), 4 * int(values.get("blocks", "1")), result.stderr)

    def test_chains_beyond_branch_reach(self):
        # Blocks more than 128 MiB apart cannot be joined by a direct branch. A tiny range sends every chain the far
        # way, through the exit stub's record; before, each such exit went back to the dispatcher every time.
        code = "import json; [json.dumps({'a': [i, str(i)]}) for i in range(50000)]; print(sum(range(10**6)))"
        result = run_guest(["/usr/bin/python3", "-c", code],
                           host_env={"PINGUIN_NATIVE_STATS": "1", "PINGUIN_NATIVE_BRANCH_RANGE": "0"}, timeout=900)
        self.assertEqual(result.stdout, b"499999500000\n", result.stderr)
        values = stats(result)
        self.assertGreater(int(values.get("far_chains", "0")), 1000, result.stderr)
        self.assertLess(int(values.get("lookups", "999999999")), 4 * int(values.get("blocks", "1")), result.stderr)

    def test_subprocess_from_python(self):
        script = "import subprocess; print(subprocess.run(['/usr/bin/echo', 'x'], capture_output=True).stdout.decode().strip())"
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.stdout, b"x\n", result.stderr)

    def test_posix_spawn_from_rust(self):
        result = bash("timeout 5 /usr/bin/true; echo $?", timeout=300)
        self.assertEqual(result.stdout, b"0\n", result.stderr)

    def test_fork_child_frees_parent_memory(self):
        script = ("import os\n"
                  "b = bytearray(32 * 1024 * 1024)\n"
                  "b[-1] = 7\n"
                  "pid = os.fork()\n"
                  "if pid == 0:\n"
                  "    del b\n"
                  "    import gc; gc.collect()\n"
                  "    os._exit(0)\n"
                  "os.waitpid(pid, 0)\n"
                  "print(b[-1])\n")
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.stdout, b"7\n", result.stderr)

    def test_kill_blocked_fifo_reader(self):
        started = time.monotonic()
        result = bash("rm -f /tmp/p; mkfifo /tmp/p; exec 3<>/tmp/p; cat <&3 & pid=$!; sleep 1; kill $pid; "
                      "wait $pid; echo $?; rm -f /tmp/p", timeout=120)
        self.assertEqual(result.stdout, b"143\n", result.stderr)
        self.assertLess(time.monotonic() - started, 60)

    def test_kill_busy_loop(self):
        started = time.monotonic()
        result = bash("bash -c 'while :; do :; done' & pid=$!; sleep 1; kill $pid; wait $pid; echo $?", timeout=120)
        self.assertEqual(result.stdout, b"143\n", result.stderr)
        self.assertLess(time.monotonic() - started, 60)

    def test_pipe_capacity(self):
        result = bash("yes | sleep 2; echo done", host_env={"PINGUIN_NATIVE_STATS": "1"}, timeout=300)
        self.assertEqual(result.stdout, b"done\n", result.stderr)
        self.assertLessEqual(int(stats(result).get("pipe_peak_kib", "999999")), 1024, result.stderr)


if __name__ == "__main__":
    unittest.main()
