import unittest

from native_helpers import BUILD, build, run_guest, TempRoot


class RunTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_hostcall(self):
        root = TempRoot()
        try:
            target = root.path / "hostcall"
            target.write_bytes((BUILD / "guest/hostcall").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/hostcall"], root=root.path, host_env={"MD_TEST_HOSTCALLS": "1"})
        finally:
            root.cleanup()
        self.assertEqual(result.stdout, b"HOSTCALL ok\n", result.stderr)

    def test_fault_with_bad_stack_kills_only_the_guest(self):
        root = TempRoot()
        try:
            target = root.path / "badstack"
            target.write_bytes((BUILD / "guest/badstack").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/badstack"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 128 + 11, result.stderr)

    def test_static_hello(self):
        root = TempRoot()
        try:
            target = root.path / "hello"
            target.write_bytes((BUILD / "guest/hello_static").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/hello"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.stdout, b"hello\n", result.stderr)
        self.assertEqual(result.returncode, 7)

    def test_dynamic_true(self):
        result = run_guest(["/usr/bin/true"])
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_dynamic_echo(self):
        result = run_guest(["/usr/bin/echo", "a", "b"])
        self.assertEqual(result.stdout, b"a b\n", result.stderr)
        self.assertEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
