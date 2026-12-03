import subprocess
import unittest

from native_helpers import BUILD, NATIVE, QEMU, SYSROOT, build, run_guest, TempRoot


class RunTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_runner_releases_host_resources_after_success_and_load_failure(self):
        subprocess.run(["make", "-s", "-C", str(NATIVE), "build/linux/runner-lifetime"], check=True)
        root = TempRoot()
        try:
            target = root.path / "hello"
            target.write_bytes((BUILD / "guest/hello_static").read_bytes())
            target.chmod(0o755)
            result = subprocess.run([QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"),
                                     str(BUILD / "runner-lifetime"), str(root.path)], capture_output=True, timeout=90)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_hostcall(self):
        root = TempRoot()
        try:
            target = root.path / "hostcall"
            target.write_bytes((BUILD / "guest/hostcall").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/hostcall"], root=root.path, host_env={"MD_TEST_HOSTCALLS": "1"})
            slow = run_guest(["/hostcall"], root=root.path,
                             host_env={"MD_TEST_HOSTCALLS": "1", "MD_TEST_SLOW_HOSTCALLS": "1"})
            untimed = run_guest(["/hostcall"], root=root.path,
                                host_env={"MD_TEST_HOSTCALLS": "1", "MD_TEST_UNTIMED_HOSTCALLS": "1",
                                          "MD_NATIVE_TRACE_HOSTCALLS": "1"})
        finally:
            root.cleanup()
        self.assertEqual(result.stdout, b"HOSTCALL ok\n", result.stderr)
        # hc_halve (float in, float out) is made from translated code; hc_mixed (narrow integers) and hc_missing (no
        # such call) still leave it, and give the same results.
        self.assertIn(b"fast host calls: 1\n", result.stderr)
        self.assertEqual(slow.stdout, b"HOSTCALL ok\n", slow.stderr)
        self.assertIn(b"fast host calls: 0\n", slow.stderr)
        self.assertEqual(untimed.stdout, b"HOSTCALL ok\n", untimed.stderr)
        self.assertIn(b"fast host calls: 0\n", untimed.stderr)
        self.assertIn(b"hostcall 0 (", untimed.stderr)
        self.assertNotIn(b"hostcall 1 (", untimed.stderr)  # hc_halve still bypasses the dispatcher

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


class KillAllTests(unittest.TestCase):
    """md_native_kill_all (SIGUSR1 to mdlinux) ends every guest process, including ones blocked in waits, so an app
    can stop a session and start another in the same process."""

    @classmethod
    def setUpClass(cls):
        build()

    def test_kill_all_ends_blocked_processes(self):
        import os, signal, subprocess, time
        from native_helpers import QEMU, ROOT, SYSROOT
        # A shell blocked reading its pipe while a child sleeps and another waits in a FIFO open.
        script = "sleep 600 & mkfifo /tmp/md-kill-fifo 2>/dev/null; cat /tmp/md-kill-fifo & read line; echo never"
        command = [QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"), str(BUILD / "mdlinux"), "--root", str(ROOT),
                   "--", "/usr/bin/bash", "-c", script]
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            time.sleep(15)
            self.assertIsNone(process.poll(), "the session ended before the kill")
            started = time.monotonic()
            process.send_signal(signal.SIGUSR1)
            out, err = process.communicate(timeout=60)
        finally:
            if process.poll() is None:
                process.kill()
            (ROOT / "tmp/md-kill-fifo").unlink(missing_ok=True)
        self.assertLess(time.monotonic() - started, 60)
        self.assertNotIn(b"never", out)
        self.assertEqual(process.returncode, 128 + 9, err.decode(errors="replace")[-2000:])


if __name__ == "__main__":
    unittest.main()
