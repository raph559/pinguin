import os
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

    @unittest.skipIf(os.environ.get("MD_NATIVE_PAGE_SIZE"), "a simulated page size keeps the host's placement")
    def test_large_reservation_is_aligned_to_its_size(self):
        # Chromium's allocator needs its pools aligned to their size and otherwise reserves twice the size to trim.
        code = ("import ctypes; l = ctypes.CDLL(None); l.mmap.restype = ctypes.c_void_p; "
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]; "
                "print([l.mmap(None, n << 30, 0, 0x22, -1, 0) % (min(n, 16) << 30) for n in (4, 8, 32)])")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600)
        self.assertEqual(result.stdout, b"[0, 0, 0]\n", result.stderr)

    def test_writes_into_a_code_page_from_several_threads(self):
        # The thread that loses the race to unprotect a page holding code retries instead of getting SIGSEGV.
        root = TempRoot()
        try:
            target = root.path / "writerace"
            target.write_bytes((BUILD / "guest/writerace").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/writerace"], root=root.path, timeout=300)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])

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
