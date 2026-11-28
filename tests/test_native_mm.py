import unittest

from native_helpers import BUILD, TempRoot, build, run_guest


class MemoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_python_sum(self):
        result = run_guest(["/usr/bin/python3", "-c", "print(sum(range(10**6)))"], timeout=600)
        self.assertEqual(result.stdout, b"499999500000\n", result.stderr)

    def test_large_alloc(self):
        result = run_guest(["/usr/bin/python3", "-c", "b=bytearray(256*1024*1024); print(len(b))"], timeout=600)
        self.assertEqual(result.stdout, b"268435456\n", result.stderr)

    def test_self_modifying(self):
        root = TempRoot()
        try:
            smc = root.path / "smc"
            smc.write_bytes((BUILD / "guest/smc").read_bytes())
            smc.chmod(0o755)
            result = run_guest(["/smc"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 3, result.stderr)


if __name__ == "__main__":
    unittest.main()
