import re
import time
import unittest

from native_helpers import BUILD, ROOT, build, run_guest


class NativeJitTests(unittest.TestCase):
    """FEX's code run as it is (core/jitpool.c, PINGUIN_NATIVE_FEX_JIT=native), checked by tests/guest/nativejit.c."""

    @classmethod
    def setUpClass(cls):
        build()
        target = ROOT / "opt/pinguin"
        target.mkdir(parents=True, exist_ok=True)
        for name in ("nativejit", "describeaddr"):
            (target / name).write_bytes((BUILD / "guest" / name).read_bytes())
            (target / name).chmod(0o755)

    def check(self, result):
        output = result.stdout.decode() + result.stderr.decode()
        self.assertEqual(result.returncode, 0, output)
        self.assertNotIn("FAIL", output)
        self.assertEqual(output.count(": ok"), 17, output)

    def test_contract(self):
        self.check(run_guest(["/opt/pinguin/nativejit"], host_env={"PINGUIN_NATIVE_FEX_JIT": "native"}))

    def test_contract_while_the_cache_resets(self):
        # A small cache resets again and again while a thread spins in code memory: each reset waits for it to leave.
        self.check(run_guest(["/opt/pinguin/nativejit"],
                             host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_JIT_KB": "128"}))

    def test_exit_while_a_thread_spins_in_code_memory(self):
        started = time.monotonic()
        result = run_guest(["/opt/pinguin/nativejit", "exit"], host_env={"PINGUIN_NATIVE_FEX_JIT": "native"}, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())
        self.assertLess(time.monotonic() - started, 30)

    def test_code_memory_given_back_goes_back_to_the_system(self):
        # FEX gives its code buffers back when it clears its cache, and on iOS the debugger writes every page of the
        # region to authorise it: free chunks must not keep their written pages. Both layouts: one view (Linux) and
        # the same memory mapped twice, written through one view and run from the other (iOS).
        for layout in ({}, {"PINGUIN_NATIVE_JIT_DUAL": "1"}):
            with self.subTest(layout=layout):
                result = run_guest(["/opt/pinguin/nativejit", "giveback"],
                                   host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_STATS": "1", **layout})
                output = result.stdout.decode() + result.stderr.decode()
                self.assertEqual(result.returncode, 0, output)
                self.assertNotIn("FAIL", output)
                self.assertEqual(output.count(": ok"), 6, output)
                self.assertEqual(output.count("FEX code memory: free chunks go back to the system"), 1, output)
                # Counted by the layer from the host's pages, after the program ended and gave everything back.
                free = re.search(r"FEX code memory: \d+ MiB in use \(peak (\d+) of \d+, (\d+) MiB written while free\)",
                                 output)
                self.assertIsNotNone(free, output)
                self.assertGreaterEqual(int(free.group(1)), 16, output)
                self.assertEqual(int(free.group(2)), 0, output)
                # On Linux the pages are punched out at once: the 16 MiB taken again were all taken back by the system.
                self.assertEqual(output.count("FEX code memory: code is written again in pages the system took back, "
                                              "first at "), 1, output)
                self.assertIn(" (16384 KiB)\n", output)
                self.assertRegex(output, r"FEX code memory: .* faults; free chunks given back, 16384 KiB taken back by "
                                         r"the system and written again\n", output)

    def test_the_layer_names_a_host_address(self):
        # FEX's fault lines name the host library of a fault outside its own code through 0x4d46(7), in every mode.
        result = run_guest(["/opt/pinguin/describeaddr"])
        self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())
        self.assertRegex(result.stdout.decode(), r"^describeaddr\+0x[0-9a-f]+\ndescribe: refusals ok\n$")

    def test_without_the_mode_the_call_is_refused(self):
        # FEX then allocates its own memory, as it would anywhere.
        result = run_guest(["/opt/pinguin/nativejit"])
        self.assertEqual(result.returncode, 1)
        self.assertIn("mode 3): FAIL", result.stdout.decode())


if __name__ == "__main__":
    unittest.main()
