import os
import signal
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

SHIM = Path(__file__).resolve().parent.parent / "steam" / "taskset"

# Stands in for Steam's web helper: reports its parent and arguments, then waits or exits as asked.
HELPER = """#!/bin/bash
echo "ppid $PPID" > "$OUT"
echo "args $*" >> "$OUT"
trap 'echo "got TERM" >> "$OUT"; exit 7' TERM
[ "${MODE:-}" = exit ] && exit 3
while :; do sleep 0.1; done
"""


class TasksetShimTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.helper = Path(self.dir.name) / "steamwebhelper"
        self.helper.write_text(HELPER)
        self.helper.chmod(0o755)
        self.out = Path(self.dir.name) / "out"

    def tearDown(self):
        self.dir.cleanup()

    def start(self, mode=""):
        env = dict(os.environ, OUT=str(self.out), MODE=mode, PINGUIN_WEBHELPER_FLAGS="--single-process")
        return subprocess.Popen(["bash", str(SHIM), "0xff", str(self.helper), "-lang=en_US", "--", "url"], env=env,
                                stderr=subprocess.DEVNULL)

    def wait_for_output(self):
        for _ in range(100):
            if self.out.exists() and "args" in self.out.read_text():
                return self.out.read_text()
            time.sleep(0.05)
        self.fail("the helper did not start")

    def test_helper_is_a_child_of_the_shim_with_the_flags(self):
        # Steam rejects its web UI's connection when the helper is Steam's direct child.
        shim = self.start(mode="exit")
        text = self.wait_for_output()
        self.assertEqual(shim.wait(timeout=10), 3)
        self.assertIn("ppid %d\n" % shim.pid, text)
        self.assertIn("args -lang=en_US --no-zygote --no-sandbox --in-process-gpu --single-process -- url", text)

    def test_signals_reach_the_helper(self):
        shim = self.start()
        self.wait_for_output()
        shim.send_signal(signal.SIGTERM)
        self.assertEqual(shim.wait(timeout=10), 7)
        self.assertIn("got TERM", self.out.read_text())


if __name__ == "__main__":
    unittest.main()
