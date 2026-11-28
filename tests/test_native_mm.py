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

    @unittest.skipIf(os.environ.get("MD_NATIVE_PAGE_SIZE"), "a simulated page size keeps the host's placement")
    def test_freed_large_reservation_is_kept_for_the_next_one(self):
        # Steam's web helper restarts reserve 32 GiB again; another mapping that slipped into the freed range made
        # every restart fail. The range stays reserved, and fixed mappings may still take it.
        code = ("import ctypes; l = ctypes.CDLL(None); l.mmap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "l.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]\n"
                "G = 1 << 30\n"
                "big = l.mmap(None, 8 * G, 0, 0x22, -1, 0)\n"
                "l.munmap(big, 8 * G)\n"
                "small = l.mmap(big, 1 << 20, 3, 0x22, -1, 0)\n"
                "print('small elsewhere', not big <= small < big + 8 * G)\n"
                "print('same again', l.mmap(None, 8 * G, 0, 0x22, -1, 0) == big)\n"
                "l.munmap(big, 8 * G)\n"
                "print('half fits', l.mmap(None, 4 * G, 0, 0x22, -1, 0) == big)\n"
                "l.munmap(big, 4 * G)\n"
                "print('fixed', l.mmap(big + G, 1 << 20, 3, 0x32, -1, 0) == big + G)\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600)
        self.assertEqual(result.stdout, b"small elsewhere True\nsame again True\nhalf fits True\nfixed True\n",
                         result.stderr)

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
