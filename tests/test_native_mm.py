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

    def test_many_protection_changes_keep_the_map_complete(self):
        # Chromium's allocator flips protections page by page. The table held 8192 entries, never merged neighbours,
        # dropped entries silently when full and updated only 64 of them per call: Steam's web helper then wrote to
        # memory the table had lost, and crashed.
        code = ("import ctypes\n"
                "l = ctypes.CDLL(None, use_errno=True); l.mmap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "l.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "N, P = 24000, 4096\n"
                "buf = l.mmap(None, N * P, 3, 0x22, -1, 0)\n"
                "print('flips', all(l.mprotect(buf + i * P, P, 1) == 0 for i in range(0, N, 2)))\n"
                "print('restore', l.mprotect(buf, N * P, 3))\n"
                "lines = [x.split() for x in open('/proc/self/maps')]\n"
                "inside = [(int(a.split('-')[0], 16), int(a.split('-')[1], 16), perm) for a, perm, *_ in lines]\n"
                "inside = [m for m in inside if m[0] < buf + N * P and m[1] > buf]\n"
                "print('all writable', all(m[2].startswith('rw') for m in inside), len(inside) < 8)\n"
                "covered = sum(min(m[1], buf + N * P) - max(m[0], buf) for m in inside)\n"
                "print('covered', covered == N * P)\n"
                "ctypes.memset(buf, 1, N * P)\n"
                "print('written')\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=900)
        self.assertEqual(result.stdout, b"flips True\nrestore 0\nall writable True True\ncovered True\nwritten\n",
                         result.stderr[-2000:])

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
