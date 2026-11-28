import time
import unittest

from native_helpers import BUILD, ROOT, bash, build


class SignalTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()
        target = ROOT / "opt/pinguin"
        target.mkdir(parents=True, exist_ok=True)
        (target / "segv").write_bytes((BUILD / "guest/segv").read_bytes())
        (target / "segv").chmod(0o755)

    def test_trap_usr1(self):
        result = bash('trap "echo caught" USR1; kill -USR1 $$; echo after')
        self.assertEqual(result.stdout, b"caught\nafter\n", result.stderr)

    def test_background_wait(self):
        started = time.monotonic()
        result = bash("sleep 1 & wait; echo done", timeout=120)
        self.assertEqual(result.stdout, b"done\n", result.stderr)
        self.assertLess(time.monotonic() - started, 60)

    def test_segfault_status(self):
        result = bash("/opt/pinguin/segv; echo $?")
        self.assertEqual(result.stdout, b"139\n", result.stderr)

    def test_sigpipe(self):
        result = bash("yes | head -n 1", timeout=120)
        self.assertEqual(result.stdout, b"y\n", result.stderr)
        self.assertEqual(result.returncode, 0)

    def test_python_signal_handler(self):
        script = "import os, signal\nsignal.signal(signal.SIGUSR1, lambda s, f: print('handled', s))\nos.kill(os.getpid(), signal.SIGUSR1)\nprint('done')"
        result = bash(f"python3 -c \"{script}\"", timeout=300)
        self.assertEqual(result.stdout, b"handled 10\ndone\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
